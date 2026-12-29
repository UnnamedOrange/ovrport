/* SPDX-License-Identifier: MIT
 * A fake next loader / runtime for the host test: answers a small set of
 * OpenXR functions and records what the dispatcher passed on (mock_state). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openxr/openxr.h>

#include "mock_state.h"

__attribute__((visibility("default"))) mock_state_t mock_state;

static const char *const k_ext[] = {"XR_KHR_android_create_instance", "XR_EXT_local_floor", "XR_FB_passthrough",
                                    "XR_KHR_opengl_es_enable", "XR_EXT_hand_tracking", "XR_FB_display_refresh_rate",
                                    "XR_VALVE_frame_controller_interaction"};
#define EXT_COUNT (sizeof k_ext / sizeof k_ext[0])

static char g_paths[256][XR_MAX_PATH_LENGTH];
static int g_path_count;

static XrResult XRAPI_CALL m_init(const XrLoaderInitInfoBaseHeaderKHR *i) { (void)i; mock_state.init_calls++; return XR_SUCCESS; }

static XrResult XRAPI_CALL m_enum_ext(const char *layer, uint32_t cap, uint32_t *n, XrExtensionProperties *p)
{
    (void)layer;
    *n = EXT_COUNT;
    if (!cap)
        return XR_SUCCESS;
    if (cap < EXT_COUNT)
        return XR_ERROR_SIZE_INSUFFICIENT;
    for (size_t i = 0; i < EXT_COUNT; i++) {
        snprintf(p[i].extensionName, sizeof p[i].extensionName, "%s", k_ext[i]);
        p[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_create_instance(const XrInstanceCreateInfo *info, XrInstance *out)
{
    mock_state.create_calls++;
    mock_state.api_version = info->applicationInfo.apiVersion;
    if (XR_VERSION_MINOR(info->applicationInfo.apiVersion) == 1)
        return XR_ERROR_API_VERSION_UNSUPPORTED;
    mock_state.ext_count = info->enabledExtensionCount;
    for (uint32_t i = 0; i < info->enabledExtensionCount && i < 32; i++)
        snprintf(mock_state.ext[i], sizeof mock_state.ext[i], "%s", info->enabledExtensionNames[i]);
    mock_state.android_chained = 0;
    for (const XrBaseInStructure *p = info->next; p; p = p->next)
        if (p->type == XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR)
            mock_state.android_chained = 1;
    *out = (XrInstance)(uintptr_t)0x1234;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_destroy_instance(XrInstance i) { (void)i; return XR_SUCCESS; }

static XrResult XRAPI_CALL m_instance_props(XrInstance i, XrInstanceProperties *p)
{
    (void)i;
    p->runtimeVersion = XR_MAKE_VERSION(2, 18, 0);
    snprintf(p->runtimeName, sizeof p->runtimeName, "SteamVR/OpenXR");
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_system_props(XrInstance i, XrSystemId s, XrSystemProperties *p)
{
    (void)i;
    (void)s;
    mock_state.system_props_next = p->next;
    snprintf(p->systemName, sizeof p->systemName, "Steam Frame");
    p->vendorId = 0x28de;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_poll(XrInstance i, XrEventDataBuffer *e)
{
    (void)i;
    (void)e;
    return mock_state.poll_calls++ == 0 ? XR_ERROR_RUNTIME_FAILURE : XR_EVENT_UNAVAILABLE;
}

static XrResult XRAPI_CALL m_create_space(XrSession s, const XrReferenceSpaceCreateInfo *i, XrSpace *out)
{
    (void)s;
    mock_state.space_type = i->referenceSpaceType;
    mock_state.space_y = i->poseInReferenceSpace.position.y;
    *out = (XrSpace)(uintptr_t)(0x100 + i->referenceSpaceType);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_destroy_space(XrSpace s) { (void)s; return XR_SUCCESS; }

static XrResult XRAPI_CALL m_locate(XrSpace s, XrSpace b, XrTime t, XrSpaceLocation *l)
{
    (void)s;
    (void)b;
    mock_state.locate_time = t;
    l->locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    l->pose = (XrPosef){{0, 0, 0, 1}, {0, mock_state.head_height, 0}};
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_views(XrInstance i, XrSystemId s, XrViewConfigurationType t, uint32_t cap, uint32_t *n,
                                   XrViewConfigurationView *v)
{
    (void)i;
    (void)s;
    (void)t;
    *n = 2;
    for (uint32_t k = 0; k < cap && k < 2; k++) {
        if (v[k].type != XR_TYPE_VIEW_CONFIGURATION_VIEW)
            return XR_ERROR_VALIDATION_FAILURE;
        v[k].recommendedImageRectWidth = v[k].recommendedImageRectHeight = 2000;
        v[k].maxImageRectWidth = v[k].maxImageRectHeight = 4096;
        v[k].recommendedSwapchainSampleCount = v[k].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_create_swapchain(XrSession s, const XrSwapchainCreateInfo *i, XrSwapchain *out)
{
    (void)s;
    mock_state.swapchain = *i;
    if (mock_state.swapchain_result != XR_SUCCESS)
        return mock_state.swapchain_result;
    *out = (XrSwapchain)(uintptr_t)0x777;
    return XR_SUCCESS;
}

typedef struct {
    XrStructureType type;
    const void *next;
    void *display;
    void *config;
    void *context;
} mock_gles_binding_t;

__attribute__((visibility("default"))) void *eglGetCurrentContext(void) { return mock_state.egl_current_context; }
__attribute__((visibility("default"))) void *eglGetCurrentDisplay(void) { return mock_state.egl_current_display; }
__attribute__((visibility("default"))) unsigned int eglQueryContext(void *dpy, void *ctx, int attr, int *val)
{
    if (dpy == mock_state.egl_current_display && ctx == mock_state.egl_current_context && attr == 0x3028 && val) {
        *val = mock_state.egl_config_id;
        return 1;
    }
    return 0;
}
__attribute__((visibility("default"))) unsigned int eglChooseConfig(void *dpy, const int *attribs, void **cfgs,
                                                                    int cfg_size, int *num_cfg)
{
    if (dpy == mock_state.egl_current_display && attribs && attribs[0] == 0x3028 &&
        attribs[1] == mock_state.egl_config_id && cfgs && cfg_size >= 1 && num_cfg) {
        cfgs[0] = mock_state.egl_matched_config;
        *num_cfg = 1;
        return 1;
    }
    return 0;
}

static XrResult XRAPI_CALL m_create_session(XrInstance i, const XrSessionCreateInfo *c, XrSession *s)
{
    (void)i;
    mock_state.session_calls++;
    mock_state.session_gles_display = NULL;
    mock_state.session_gles_config = NULL;
    mock_state.session_gles_context = NULL;
    for (const XrBaseInStructure *p = c ? c->next : NULL; p; p = p->next) {
        if ((int)p->type == 1000024001) {
            const mock_gles_binding_t *g = (const mock_gles_binding_t *)p;
            mock_state.session_gles_display = g->display;
            mock_state.session_gles_config = g->config;
            mock_state.session_gles_context = g->context;
            if (mock_state.reject_gles_context && g->context == mock_state.reject_gles_context)
                return XR_ERROR_INITIALIZATION_FAILED;
        }
    }
    *s = (XrSession)(uintptr_t)0x5e55;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_locate_views(XrSession s, const XrViewLocateInfo *i, XrViewState *st, uint32_t cap,
                                          uint32_t *n, XrView *v)
{
    (void)s;
    (void)i;
    if (st)
        st->viewStateFlags = mock_state.locate_views_flags;
    if (n)
        *n = 2;
    for (uint32_t k = 0; v && k < cap && k < 2; k++)
        v[k] = mock_state.locate_views_out[k];
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_end_frame(XrSession s, const XrFrameEndInfo *info)
{
    (void)s;
    mock_state.frame_layers = info->layerCount;
    mock_state.frame_view_chain = -1;
    mock_state.frame_layer_chain = -1;
    for (uint32_t i = 0; i < info->layerCount && i < 8; i++) {
        const XrCompositionLayerBaseHeader *l = info->layers[i];
        mock_state.frame_types[i] = l->type;
        mock_state.frame_flags[i] = l->layerFlags;
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const XrCompositionLayerProjection *p = (const XrCompositionLayerProjection *)l;
            const XrBaseInStructure *n = p->views[0].next;
            mock_state.frame_view_chain = n ? (int)n->type : 0;
            mock_state.frame_view_chain_len = 0;
            for (; n; n = n->next)
                mock_state.frame_view_chain_len++;
            const XrBaseInStructure *ln = l->next;
            mock_state.frame_layer_chain = ln ? (int)ln->type : 0;
            mock_state.frame_layer_chain_len = 0;
            for (; ln; ln = ln->next)
                mock_state.frame_layer_chain_len++;
        }
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_string_to_path(XrInstance i, const char *s, XrPath *p)
{
    (void)i;
    for (int k = 0; k < g_path_count; k++)
        if (!strcmp(g_paths[k], s)) {
            *p = (XrPath)(k + 1);
            return XR_SUCCESS;
        }
    snprintf(g_paths[g_path_count], XR_MAX_PATH_LENGTH, "%s", s);
    *p = (XrPath)(++g_path_count);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_path_to_string(XrInstance i, XrPath p, uint32_t cap, uint32_t *n, char *buf)
{
    (void)i;
    if (!p || (int)p > g_path_count)
        return XR_ERROR_PATH_INVALID;
    *n = (uint32_t)strlen(g_paths[p - 1]) + 1;
    if (cap)
        snprintf(buf, cap, "%s", g_paths[p - 1]);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_suggest(XrInstance i, const XrInteractionProfileSuggestedBinding *s)
{
    char name[XR_MAX_PATH_LENGTH];
    uint32_t n;
    m_path_to_string(i, s->interactionProfile, sizeof name, &n, name);
    mock_state.suggest_calls++;
    if (strstr(name, "bytedance"))
        return XR_ERROR_PATH_UNSUPPORTED;
    if (!strcmp(name, "/interaction_profiles/oculus/touch_controller")) {
        mock_state.touch_bindings = s->countSuggestedBindings;
        for (uint32_t k = 0; k < s->countSuggestedBindings && k < 16; k++)
            m_path_to_string(i, s->suggestedBindings[k].binding, sizeof mock_state.touch_paths[k], &n,
                             mock_state.touch_paths[k]);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_create_action(XrActionSet set, const XrActionCreateInfo *info, XrAction *action)
{
    (void)set;
    static uintptr_t id = 0x1000;
    *action = (XrAction)++id;
    return info ? XR_SUCCESS : XR_ERROR_VALIDATION_FAILURE;
}

static XrResult XRAPI_CALL m_destroy_action(XrAction action)
{
    return (uintptr_t)action >= 0x1000 ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;
}

static XrResult XRAPI_CALL m_destroy_set(XrActionSet set)
{
    return set ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;
}

static XrResult XRAPI_CALL m_action_space(XrSession session, const XrActionSpaceCreateInfo *info, XrSpace *space)
{
    (void)session;
    mock_state.action_space = *info;
    *space = (XrSpace)(uintptr_t)0x555;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_current_profile(XrSession s, XrPath u, XrInteractionProfileState *st)
{
    (void)s;
    (void)u;
    st->interactionProfile = mock_state.current_profile;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_haptic(XrSession s, const XrHapticActionInfo *i, const XrHapticBaseHeader *h)
{
    (void)s;
    (void)i;
    mock_state.haptic_calls++;
    if (h->type == XR_TYPE_HAPTIC_VIBRATION)
        mock_state.last_vibration = *(const XrHapticVibration *)h;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_perf(XrSession s, XrPerfSettingsDomainEXT d, XrPerfSettingsLevelEXT l)
{
    (void)s;
    mock_state.perf_calls++;
    mock_state.perf_domain = d;
    mock_state.perf_level = l;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_layer_res(XrSession s, const void *i, XrRecommendedLayerResolutionMETA *r)
{
    (void)s;
    (void)i;
    r->recommendedImageDimensions.width = 3000;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL m_fancy(void) { return (XrResult)42; }

static XrResult XRAPI_CALL m_gipa(XrInstance instance, const char *name, PFN_xrVoidFunction *fn);

static const struct {
    const char *name;
    void *fn;
    int global;
} k_fns[] = {
    {"xrGetInstanceProcAddr", (void *)m_gipa, 1},
    {"xrInitializeLoaderKHR", (void *)m_init, 1},
    {"xrEnumerateInstanceExtensionProperties", (void *)m_enum_ext, 1},
    {"xrCreateInstance", (void *)m_create_instance, 1},
    {"xrDestroyInstance", (void *)m_destroy_instance, 0},
    {"xrGetInstanceProperties", (void *)m_instance_props, 0},
    {"xrGetSystemProperties", (void *)m_system_props, 0},
    {"xrPollEvent", (void *)m_poll, 0},
    {"xrCreateAction", (void *)m_create_action, 0},
    {"xrDestroyAction", (void *)m_destroy_action, 0},
    {"xrDestroyActionSet", (void *)m_destroy_set, 0},
    {"xrCreateActionSpace", (void *)m_action_space, 0},
    {"xrCreateReferenceSpace", (void *)m_create_space, 0},
    {"xrDestroySpace", (void *)m_destroy_space, 0},
    {"xrLocateSpace", (void *)m_locate, 0},
    {"xrEnumerateViewConfigurationViews", (void *)m_views, 0},
    {"xrCreateSwapchain", (void *)m_create_swapchain, 0},
    {"xrCreateSession", (void *)m_create_session, 0},
    {"xrLocateViews", (void *)m_locate_views, 0},
    {"xrEndFrame", (void *)m_end_frame, 0},
    {"xrStringToPath", (void *)m_string_to_path, 0},
    {"xrPathToString", (void *)m_path_to_string, 0},
    {"xrSuggestInteractionProfileBindings", (void *)m_suggest, 0},
    {"xrGetCurrentInteractionProfile", (void *)m_current_profile, 0},
    {"xrApplyHapticFeedback", (void *)m_haptic, 0},
    {"xrPerfSettingsSetPerformanceLevelEXT", (void *)m_perf, 0},
    {"xrGetRecommendedLayerResolutionMETA", (void *)m_layer_res, 0},
    {"xrFancyMockFunctionMOCK", (void *)m_fancy, 0},
};

static XrResult XRAPI_CALL m_gipa(XrInstance instance, const char *name, PFN_xrVoidFunction *fn)
{
    mock_state.gipa_calls++;
    *fn = NULL;
    for (size_t i = 0; i < sizeof k_fns / sizeof k_fns[0]; i++)
        if (!strcmp(k_fns[i].name, name)) {
            if (!instance && !k_fns[i].global)
                return XR_ERROR_HANDLE_INVALID;
            *fn = (PFN_xrVoidFunction)k_fns[i].fn;
            return XR_SUCCESS;
        }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

__attribute__((visibility("default"))) XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance instance, const char *name,
                                                                                 PFN_xrVoidFunction *fn)
{
    return m_gipa(instance, name, fn);
}
