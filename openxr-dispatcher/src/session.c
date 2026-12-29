/* SPDX-License-Identifier: MIT
 *
 * Sessions, spaces, views and swapchains.
 *
 *  - xrCreateSession: notes Vulkan sessions; applies cpulevel/gpulevel; with
 *    force_passthrough creates a running passthrough and a reconstruction layer
 *    (started at xrBeginSession, paused at xrEndSession, destroyed with the
 *    session), shown behind the game by xrEndFrame.
 *  - xrPerfSettingsSetPerformanceLevelEXT: cpulevel/gpulevel 1..4 replace the
 *    game's level (power savings .. boost); repeats are answered locally.
 *  - xrCreateReferenceSpace: LOCAL_FLOOR and Meta's private types
 *    1000043000..1000043004 (XR_OCULUS_common_reference_spaces) become native
 *    LOCAL_FLOOR (1000426000, 1000043001) or LOCAL (the others) when the
 *    runtime has XR_EXT_local_floor; otherwise LOCAL, lowered by the head
 *    height above the STAGE floor for the floor types (1.7 m if implausible).
 *  - xrLocateSpace: time 0 means "now".
 *  - xrEnumerateViewConfigurationViews: output structs initialised; fixed
 *    texture size from the settings.
 *  - xrCreateSwapchain: usage flags OVRPort strips are stripped (mutable format,
 *    transfer, storage, input attachment); a VkFormat in a GLES session is
 *    translated. Unlike OVRPort nothing aborts: oversized swapchains and
 *    unknown formats go to the runtime, which decides.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dispatch.h"
#include "hooks.h"

bool xd_vulkan_session;
static XrSession g_session;
static XrTime g_last_predicted;

static int64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* ------------------------------------------------------------- perf levels */

static int g_last_level[2] = {0x7fffffff, 0x7fffffff}; /* CPU, GPU */

XRAPI_ATTR XrResult XRAPI_CALL xd_xrPerfSettingsSetPerformanceLevelEXT(XrSession s, XrPerfSettingsDomainEXT domain,
                                                                       XrPerfSettingsLevelEXT level)
{
    int configured = domain == XR_PERF_SETTINGS_DOMAIN_CPU_EXT ? xd_cfg.cpu_level
                     : domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? xd_cfg.gpu_level : 0;
    if (configured > 0)
        level = (XrPerfSettingsLevelEXT)(configured * 25 - 25); /* 1..4 -> 0, 25, 50, 75 */
    int slot = domain == XR_PERF_SETTINGS_DOMAIN_CPU_EXT ? 0 : domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? 1 : -1;
    if (slot >= 0) {
        if (g_last_level[slot] == (int)level)
            return XR_SUCCESS;
        g_last_level[slot] = (int)level;
    }
    PFN_xrPerfSettingsSetPerformanceLevelEXT fn = NEXT(xrPerfSettingsSetPerformanceLevelEXT);
    XrResult r = fn ? fn(s, domain, level) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_FAILED(r))
        xd_unsupported("xrPerfSettingsSetPerformanceLevelEXT(domain %d, level %d) -> %s", domain, level,
                       xd_result_name(r));
    xd_trace("xrPerfSettingsSetPerformanceLevelEXT", r);
    return r;
}

/* ---------------------------------------------------------------- sessions */

XrPassthroughFB xd_pt;
XrPassthroughLayerFB xd_pt_layer;

static void force_passthrough_create(XrSession session)
{
    PFN_xrCreatePassthroughFB create = NEXT(xrCreatePassthroughFB);
    PFN_xrCreatePassthroughLayerFB layer = NEXT(xrCreatePassthroughLayerFB);
    if (!create || !layer) {
        xd_unsupported("force_passthrough: the runtime has no XR_FB_passthrough");
        return;
    }
    XrPassthroughCreateInfoFB pci = {XR_TYPE_PASSTHROUGH_CREATE_INFO_FB, NULL, XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB};
    XrResult r = create(session, &pci, &xd_pt);
    if (XR_SUCCEEDED(r)) {
        XrPassthroughLayerCreateInfoFB lci = {XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB, NULL, xd_pt,
                                              XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB,
                                              XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB};
        r = layer(session, &lci, &xd_pt_layer);
    }
    xd_log(XD_INFO, "force_passthrough: passthrough %p layer %p (%s)", (void *)(uintptr_t)xd_pt,
           (void *)(uintptr_t)xd_pt_layer, xd_result_name(r));
}

/* --------------------------------------------------------- GLES EGL helper */

#define XD_EGL_CONFIG_ID 0x3028
#define XD_EGL_NONE 0x3038

typedef void *(*pfn_eglGetCurrentContext)(void);
typedef void *(*pfn_eglGetCurrentDisplay)(void);
typedef unsigned int (*pfn_eglQueryContext)(void *dpy, void *ctx, int attribute, int *value);
typedef unsigned int (*pfn_eglChooseConfig)(void *dpy, const int *attrib_list, void **configs, int config_size,
                                            int *num_config);

static struct {
    pfn_eglGetCurrentContext get_current_context;
    pfn_eglGetCurrentDisplay get_current_display;
    pfn_eglQueryContext query_context;
    pfn_eglChooseConfig choose_config;
} g_egl;
static pthread_once_t g_egl_once = PTHREAD_ONCE_INIT;

static void egl_init(void)
{
    void *h = NULL;
    g_egl.get_current_context = (pfn_eglGetCurrentContext)dlsym(RTLD_DEFAULT, "eglGetCurrentContext");
    if (g_egl.get_current_context) {
        g_egl.get_current_display = (pfn_eglGetCurrentDisplay)dlsym(RTLD_DEFAULT, "eglGetCurrentDisplay");
        g_egl.query_context = (pfn_eglQueryContext)dlsym(RTLD_DEFAULT, "eglQueryContext");
        g_egl.choose_config = (pfn_eglChooseConfig)dlsym(RTLD_DEFAULT, "eglChooseConfig");
        return;
    }
    h = dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!h)
        h = dlopen("libEGL.so", RTLD_LAZY);
    if (!h)
        return;
    g_egl.get_current_context = (pfn_eglGetCurrentContext)dlsym(h, "eglGetCurrentContext");
    g_egl.get_current_display = (pfn_eglGetCurrentDisplay)dlsym(h, "eglGetCurrentDisplay");
    g_egl.query_context = (pfn_eglQueryContext)dlsym(h, "eglQueryContext");
    g_egl.choose_config = (pfn_eglChooseConfig)dlsym(h, "eglChooseConfig");
}

static bool build_current_egl_session_info(const XrSessionCreateInfo *info, const xd_gles_binding *orig_gles,
                                           XrSessionCreateInfo *out_info, xd_gles_binding *out_gles)
{
    pthread_once(&g_egl_once, egl_init);
    if (!g_egl.get_current_context)
        return false;
    void *cur_ctx = g_egl.get_current_context();
    if (!cur_ctx || cur_ctx == orig_gles->context)
        return false;

    void *cur_dpy = g_egl.get_current_display ? g_egl.get_current_display() : NULL;
    if (!cur_dpy)
        cur_dpy = orig_gles->display;

    void *cur_cfg = orig_gles->config;
    int cfg_id = 0;
    if (cur_dpy && g_egl.query_context && g_egl.choose_config &&
        g_egl.query_context(cur_dpy, cur_ctx, XD_EGL_CONFIG_ID, &cfg_id) && cfg_id > 0) {
        int attribs[3] = {XD_EGL_CONFIG_ID, cfg_id, XD_EGL_NONE};
        void *matched_cfg = NULL;
        int num_cfg = 0;
        if (g_egl.choose_config(cur_dpy, attribs, &matched_cfg, 1, &num_cfg) && num_cfg > 0 && matched_cfg)
            cur_cfg = matched_cfg;
    }

    *out_gles = *orig_gles;
    out_gles->display = cur_dpy;
    out_gles->config = cur_cfg;
    out_gles->context = cur_ctx;

    *out_info = *info;
    out_info->next = out_gles;
    return true;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrCreateSession(XrInstance instance, const XrSessionCreateInfo *info,
                                                        XrSession *session)
{
    xd_vulkan_session = false;
    const xd_gles_binding *orig_gles = NULL;
    for (const XrBaseInStructure *p = info ? info->next : NULL; p; p = p->next) {
        if (p->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR)
            xd_vulkan_session = true;
        else if (p->type == XD_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID && !orig_gles)
            orig_gles = (const xd_gles_binding *)p;
    }
    PFN_xrCreateSession fn = NEXT(xrCreateSession);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;

    XrSessionCreateInfo patched_info;
    xd_gles_binding patched_gles;
    bool has_egl_mismatch = !xd_vulkan_session && info && orig_gles &&
                            build_current_egl_session_info(info, orig_gles, &patched_info, &patched_gles);

    XrResult r;
    if (has_egl_mismatch && (xd_runtime_bd || xd_is_pico_loader())) {
        /* PICO OS 6 / Space Pro calls eglMakeCurrent on binding->context inside
         * xrCreateSession, which fails with EGL_BAD_ACCESS when that context is
         * bound to another render thread (e.g. UE4). Use the calling thread's
         * current EGL context and matching config first, falling back to the
         * caller's original binding if that fails. */
        xd_log(XD_INFO,
               "xrCreateSession: GLES context mismatch (binding %p != current %p); "
               "using calling thread EGL context/config (cfg %p -> %p)",
               orig_gles->context, patched_gles.context, orig_gles->config, patched_gles.config);
        r = fn(instance, &patched_info, session);
        if (XR_FAILED(r)) {
            xd_log(XD_WARN, "xrCreateSession with calling thread EGL failed (%s), retrying original binding",
                   xd_result_name(r));
            r = fn(instance, info, session);
        }
    } else {
        r = fn(instance, info, session);
        if (XR_FAILED(r) && has_egl_mismatch) {
            xd_log(XD_WARN,
                   "xrCreateSession failed (%s) with GLES context mismatch (binding %p != current %p); "
                   "retrying with calling thread EGL context/config (cfg %p -> %p)",
                   xd_result_name(r), orig_gles->context, patched_gles.context, orig_gles->config, patched_gles.config);
            r = fn(instance, &patched_info, session);
        }
    }

    xd_log(XD_INFO, "xrCreateSession (%s) -> %s", xd_vulkan_session ? "Vulkan" : "GLES", xd_result_name(r));
    if (XR_FAILED(r) || !session)
        return r;
    g_session = *session;
    __atomic_store_n(&g_last_predicted, 0, __ATOMIC_RELAXED);
    g_last_level[0] = g_last_level[1] = 0x7fffffff;
    if (xd_cfg.cpu_level > 0)
        xd_xrPerfSettingsSetPerformanceLevelEXT(*session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, 0);
    if (xd_cfg.gpu_level > 0)
        xd_xrPerfSettingsSetPerformanceLevelEXT(*session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, 0);
    if (xd_cfg.force_passthrough)
        force_passthrough_create(*session);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrBeginSession(XrSession session, const XrSessionBeginInfo *info)
{
    PFN_xrBeginSession fn = NEXT(xrBeginSession);
    XrResult r = fn ? fn(session, info) : XR_ERROR_FUNCTION_UNSUPPORTED;
    PFN_xrPassthroughStartFB start = NEXT(xrPassthroughStartFB);
    if (xd_cfg.force_passthrough && xd_pt && start)
        start(xd_pt);
    xd_trace("xrBeginSession", r);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrEndSession(XrSession session)
{
    PFN_xrPassthroughPauseFB pause = NEXT(xrPassthroughPauseFB);
    if (xd_cfg.force_passthrough && xd_pt && pause)
        pause(xd_pt);
    PFN_xrEndSession fn = NEXT(xrEndSession);
    XrResult r = fn ? fn(session) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r)) {
        xd_haptics_session_destroyed(session);
        __atomic_store_n(&g_last_predicted, 0, __ATOMIC_RELAXED);
    }
    xd_trace("xrEndSession", r);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrDestroySession(XrSession session)
{
    if (xd_pt) {
        PFN_xrDestroyPassthroughLayerFB dl = NEXT(xrDestroyPassthroughLayerFB);
        PFN_xrDestroyPassthroughFB dp = NEXT(xrDestroyPassthroughFB);
        if (xd_pt_layer && dl)
            dl(xd_pt_layer);
        if (dp)
            dp(xd_pt);
        xd_pt = XR_NULL_HANDLE;
        xd_pt_layer = XR_NULL_HANDLE;
    }
    xd_haptics_session_destroyed(session);
    PFN_xrDestroySession fn = NEXT(xrDestroySession);
    XrResult r = fn ? fn(session) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (session == g_session)
        g_session = XR_NULL_HANDLE;
    xd_trace("xrDestroySession", r);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrWaitFrame(XrSession session, const XrFrameWaitInfo *info, XrFrameState *state)
{
    PFN_xrWaitFrame fn = NEXT(xrWaitFrame);
    XrResult r = fn ? fn(session, info, state) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r) && state)
        __atomic_store_n(&g_last_predicted, state->predictedDisplayTime, __ATOMIC_RELAXED);
    return r;
}

/* ------------------------------------------------------------------ spaces */

/* Head height above the STAGE floor, for floor-level spaces on runtimes without
 * XR_EXT_local_floor. OVRPort calls xrWaitFrame here to get a time; we use the
 * last predicted display time, or now. */
static float head_height(XrSession session)
{
    PFN_xrCreateReferenceSpace create = NEXT(xrCreateReferenceSpace);
    PFN_xrLocateSpace locate = NEXT(xrLocateSpace);
    PFN_xrDestroySpace destroy = NEXT(xrDestroySpace);
    float height = 0;
    XrSpace stage = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrReferenceSpaceCreateInfo ci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO, NULL, XR_REFERENCE_SPACE_TYPE_STAGE,
                                     {{0, 0, 0, 1}, {0, 0, 0}}};
    if (create && locate && XR_SUCCEEDED(create(session, &ci, &stage))) {
        ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        if (XR_SUCCEEDED(create(session, &ci, &view))) {
            XrTime t = __atomic_load_n(&g_last_predicted, __ATOMIC_RELAXED);
            XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION, NULL, 0, {{0, 0, 0, 1}, {0, 0, 0}}};
            if (XR_SUCCEEDED(locate(view, stage, t ? t : monotonic_ns(), &loc)) &&
                (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
                height = loc.pose.position.y;
        }
    }
    if (destroy && view)
        destroy(view);
    if (destroy && stage)
        destroy(stage);
    if (height < 0.3f) {
        xd_log(XD_INFO, "floor emulation: head height %.2f m is implausible, using 1.70 m", height);
        height = 1.7f;
    }
    return height;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo *info,
                                                               XrSpace *space)
{
    PFN_xrCreateReferenceSpace fn = NEXT(xrCreateReferenceSpace);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    if (!info)
        return fn(session, info, space);
    int type = (int)info->referenceSpaceType;
    bool meta = type >= XD_SPACE_META_FIRST && type < XD_SPACE_META_FIRST + 5;
    if (!meta && type != XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR)
        return fn(session, info, space);
    bool floor = type == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR || type == XD_SPACE_META_FLOOR;
    XrReferenceSpaceCreateInfo fixed = *info;
    fixed.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    float lowered = 0;
    if (floor && xd_runtime_local_floor)
        fixed.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR;
    else if (floor) {
        static float height; /* measured once, as OVRPort does */
        if (!height)
            height = head_height(session);
        lowered = height;
        fixed.poseInReferenceSpace.position.y -= height;
    }
    XrResult r = fn(session, &fixed, space);
    char key[48];
    snprintf(key, sizeof key, "space:%d", type);
    if (xd_first(key))
        xd_log(XD_INFO, "reference space %d created as %d%s (%s)", type, (int)fixed.referenceSpaceType,
               lowered ? ", lowered by the head height" : "", xd_result_name(r));
    return r;
}

static XrQuaternionf quat_mul(XrQuaternionf a, XrQuaternionf b);

static XrQuaternionf grip_rotation(XrVector3f degrees)
{
    const float k = 0.00872664626f; /* pi / 360: degrees to half angles */
    XrQuaternionf x = {sinf(degrees.x * k), 0, 0, cosf(degrees.x * k)};
    XrQuaternionf y = {0, sinf(degrees.y * k), 0, cosf(degrees.y * k)};
    XrQuaternionf z = {0, 0, sinf(degrees.z * k), cosf(degrees.z * k)};
    return quat_mul(z, quat_mul(y, x));
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo *info,
                                                            XrSpace *space)
{
    PFN_xrCreateActionSpace fn = NEXT(xrCreateActionSpace);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    /* Apply once in grip coordinates, preserving the game's translation and
     * orientation offset. The runtime handles all subsequent space queries. */
    XrActionSpaceCreateInfo adjusted;
    XrVector3f degrees;
    if (info && xd_grip_rotation(info, &degrees)) {
        adjusted = *info;
        adjusted.poseInActionSpace.orientation = quat_mul(grip_rotation(degrees), info->poseInActionSpace.orientation);
        info = &adjusted;
        xd_vlog("%s rotation: %g,%g,%g degrees", xd_cfg.rotate_aim_instead ? "aim" : "grip",
                degrees.x, degrees.y, degrees.z);
    }
    XrResult r = fn(session, info, space);
    xd_trace("xrCreateActionSpace", r);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation *loc)
{
    PFN_xrLocateSpace fn = NEXT(xrLocateSpace);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    if (time == 0)
        time = monotonic_ns(); /* as OVRPort: some Quest titles pass 0 for "now" */
    return fn(space, base, time, loc);
}

/* ------------------------------------------------------------------- views */

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system,
        XrViewConfigurationType type, uint32_t capacity, uint32_t *count, XrViewConfigurationView *views)
{
    for (uint32_t i = 0; views && i < capacity; i++) { /* some titles pass uninitialised structs */
        memset(&views[i], 0, sizeof views[i]);
        views[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    }
    PFN_xrEnumerateViewConfigurationViews fn = NEXT(xrEnumerateViewConfigurationViews);
    XrResult r = fn ? fn(instance, system, type, capacity, count, views) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r) && views && count && (xd_cfg.texture_width > 0 || xd_cfg.texture_height > 0)) {
        for (uint32_t i = 0; i < *count && i < capacity; i++) {
            if (xd_cfg.texture_width > 0)
                views[i].recommendedImageRectWidth = (uint32_t)xd_cfg.texture_width;
            if (xd_cfg.texture_height > 0)
                views[i].recommendedImageRectHeight = (uint32_t)xd_cfg.texture_height;
        }
        if (xd_first("fixed-texture"))
            xd_log(XD_INFO, "recommended eye-buffer size set to %ux%u (fixedtexturewidth/height)",
                   views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);
    }
    xd_trace("xrEnumerateViewConfigurationViews", r);
    return r;
}

/* ------------------------------------------- stereo view parallelization */

static bool quat_normalize(XrQuaternionf *q)
{
    float n2 = q->x * q->x + q->y * q->y + q->z * q->z + q->w * q->w;
    if (!isfinite(n2) || n2 < 1e-6f)
        return false;
    float inv = 1.0f / sqrtf(n2);
    q->x *= inv;
    q->y *= inv;
    q->z *= inv;
    q->w *= inv;
    return true;
}

static XrQuaternionf quat_conj(XrQuaternionf q)
{
    return (XrQuaternionf){-q.x, -q.y, -q.z, q.w};
}

static XrQuaternionf quat_mul(XrQuaternionf a, XrQuaternionf b)
{
    return (XrQuaternionf){
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

static XrVector3f quat_rotate(XrQuaternionf q, XrVector3f v)
{
    XrQuaternionf p = {v.x, v.y, v.z, 0.0f};
    XrQuaternionf r = quat_mul(quat_mul(q, p), quat_conj(q));
    return (XrVector3f){r.x, r.y, r.z};
}

static float clampf_val(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static bool reproject_fov_to_parallel(XrQuaternionf q_mid, XrQuaternionf q_eye, XrFovf fov_in, XrFovf *fov_out)
{
    if (!isfinite(fov_in.angleLeft) || !isfinite(fov_in.angleRight) || !isfinite(fov_in.angleUp) ||
        !isfinite(fov_in.angleDown))
        return false;
    if (fov_in.angleLeft >= fov_in.angleRight || fov_in.angleDown >= fov_in.angleUp)
        return false;
    if (fabsf(fov_in.angleLeft) >= 1.55f || fabsf(fov_in.angleRight) >= 1.55f || fabsf(fov_in.angleUp) >= 1.55f ||
        fabsf(fov_in.angleDown) >= 1.55f)
        return false;

    XrQuaternionf q_rel = quat_mul(quat_conj(q_mid), q_eye);
    float tL = tanf(fov_in.angleLeft);
    float tR = tanf(fov_in.angleRight);
    float tU = tanf(fov_in.angleUp);
    float tD = tanf(fov_in.angleDown);
    const XrVector3f corners[4] = {
        {tL, tU, -1.0f},
        {tR, tU, -1.0f},
        {tL, tD, -1.0f},
        {tR, tD, -1.0f},
    };
    float min_tx = 1e30f, max_tx = -1e30f;
    float min_ty = 1e30f, max_ty = -1e30f;
    for (int i = 0; i < 4; i++) {
        XrVector3f v = quat_rotate(q_rel, corners[i]);
        if (!isfinite(v.x) || !isfinite(v.y) || !isfinite(v.z) || v.z >= -0.05f)
            return false;
        float tx = v.x / (-v.z);
        float ty = v.y / (-v.z);
        if (tx < min_tx) min_tx = tx;
        if (tx > max_tx) max_tx = tx;
        if (ty < min_ty) min_ty = ty;
        if (ty > max_ty) max_ty = ty;
    }
    fov_out->angleLeft = clampf_val(atanf(min_tx), -1.48f, 1.48f);
    fov_out->angleRight = clampf_val(atanf(max_tx), -1.48f, 1.48f);
    fov_out->angleUp = clampf_val(atanf(max_ty), -1.48f, 1.48f);
    fov_out->angleDown = clampf_val(atanf(min_ty), -1.48f, 1.48f);
    return fov_out->angleLeft < fov_out->angleRight && fov_out->angleDown < fov_out->angleUp;
}

/* Quest-targeted Unity/OVRPlugin titles assume parallel per-eye view
 * orientations (left.orientation == right.orientation) and break with severe
 * opposite-eye tilt/misalignment on canted or tilted headsets (e.g. PICO Space
 * Pro / PICO OS 6, Play For Dream MR). When xrLocateViews returns non-parallel
 * primary stereo orientations, reproject both views onto their exact midpoint
 * parallel orientation with bounding asymmetric FOVs so the compositor warps
 * them cleanly onto the physical displays. Parallel runtimes are untouched. */
static void parallelize_stereo_views(XrView *views)
{
    XrQuaternionf q0 = views[0].pose.orientation;
    XrQuaternionf q1 = views[1].pose.orientation;
    if (!quat_normalize(&q0) || !quat_normalize(&q1))
        return;
    float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
    if (dot < 0.0f) {
        q1.x = -q1.x;
        q1.y = -q1.y;
        q1.z = -q1.z;
        q1.w = -q1.w;
        dot = -dot;
    }
    if (dot > 1.0f)
        dot = 1.0f;
    float angle = 2.0f * acosf(dot);
    if (!isfinite(angle) || angle <= 0.001f) /* <= ~0.06 deg: already parallel */
        return;

    XrQuaternionf q_mid = {q0.x + q1.x, q0.y + q1.y, q0.z + q1.z, q0.w + q1.w};
    if (!quat_normalize(&q_mid))
        return;

    XrFovf new_fov[2];
    if (!reproject_fov_to_parallel(q_mid, q0, views[0].fov, &new_fov[0]) ||
        !reproject_fov_to_parallel(q_mid, q1, views[1].fov, &new_fov[1]))
        return;

    views[0].pose.orientation = q_mid;
    views[1].pose.orientation = q_mid;
    views[0].fov = new_fov[0];
    views[1].fov = new_fov[1];

    if (xd_first("parallel-views")) {
        const float rad2deg = 57.2957795f;
        xd_log(XD_INFO,
               "xrLocateViews: non-parallel stereo views detected (delta %.2f deg); "
               "parallelizing orientations (L FOV [%.1f, %.1f, %.1f, %.1f] R FOV [%.1f, %.1f, %.1f, %.1f] deg)",
               angle * rad2deg,
               new_fov[0].angleLeft * rad2deg, new_fov[0].angleRight * rad2deg,
               new_fov[0].angleUp * rad2deg, new_fov[0].angleDown * rad2deg,
               new_fov[1].angleLeft * rad2deg, new_fov[1].angleRight * rad2deg,
               new_fov[1].angleUp * rad2deg, new_fov[1].angleDown * rad2deg);
    }
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrLocateViews(XrSession session, const XrViewLocateInfo *locateInfo,
                                                       XrViewState *viewState, uint32_t viewCapacityInput,
                                                       uint32_t *viewCountOutput, XrView *views)
{
    PFN_xrLocateViews fn = NEXT(xrLocateViews);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    XrResult r = fn(session, locateInfo, viewState, viewCapacityInput, viewCountOutput, views);
    if (XR_SUCCEEDED(r) && !xd_cfg.disable_parallel_views && locateInfo &&
        locateInfo->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO && views && viewCountOutput &&
        *viewCountOutput == 2 && viewCapacityInput >= 2 &&
        (!viewState || (viewState->viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))) {
        parallelize_stereo_views(views);
    }
    xd_trace("xrLocateViews", r);
    return r;
}

/* -------------------------------------------------------------- swapchains */

#define USAGE_STRIPPED (XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT |        \
                        XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT |               \
                        XR_SWAPCHAIN_USAGE_INPUT_ATTACHMENT_BIT_KHR)

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo *info,
                                                          XrSwapchain *swapchain)
{
    PFN_xrCreateSwapchain fn = NEXT(xrCreateSwapchain);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    if (!info)
        return fn(session, info, swapchain);
    XrSwapchainCreateInfo fixed = *info;
    fixed.usageFlags &= ~(XrSwapchainUsageFlags)USAGE_STRIPPED;
    if (!xd_vulkan_session && xd_looks_like_vk_format(fixed.format)) {
        int64_t gl = xd_vk_to_gl(fixed.format);
        char key[48];
        snprintf(key, sizeof key, "vkfmt:%lld", (long long)fixed.format);
        if (gl) {
            if (xd_first(key))
                xd_log(XD_INFO, "swapchain format: VkFormat %lld in a GLES session -> GL 0x%llx",
                       (long long)fixed.format, (long long)gl);
            fixed.format = gl;
        } else if (xd_first(key))
            xd_unsupported("swapchain format: VkFormat %lld in a GLES session has no GL equivalent here, passed on",
                           (long long)fixed.format);
    }
    if (fixed.width > 4096 || fixed.height > 4096) {
        char key[48];
        snprintf(key, sizeof key, "big:%ux%u", fixed.width, fixed.height);
        if (xd_first(key))
            xd_log(XD_INFO, "swapchain %ux%u is larger than a Quest allows; passed to the runtime (OVRPort aborts here)",
                   fixed.width, fixed.height);
    }
    XrResult r = fn(session, &fixed, swapchain);
    xd_vlog("xrCreateSwapchain %ux%u format %lld samples %u usage 0x%llx -> %s", fixed.width, fixed.height,
            (long long)fixed.format, fixed.sampleCount, (unsigned long long)fixed.usageFlags, xd_result_name(r));
    return r;
}
