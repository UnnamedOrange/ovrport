/* SPDX-License-Identifier: MIT
 *
 * Interaction profiles, as OVRPort's dispatcher handles them.
 *
 * xrSuggestInteractionProfileBindings:
 *  1. Bindings Touch does not have are removed (paths containing proximity_fb,
 *     input/dpad_*, input/view, input/bumper, input/squeeze/touch,
 *     input/menu/touch), so a strict runtime accepts the rest.
 *  2. X, Y and menu bound on the right hand move to the left hand, where Touch
 *     has them.
 *  3. The same bindings are suggested again for alias profiles: Pico 4 / 4S /
 *     Neo 3 for Touch, Frame and Touch Plus games, and Touch for Frame games.
 *     Any accepted alias makes the call succeed.
 * xrGetCurrentInteractionProfile reports the game's own profile when the
 * runtime picked an alias.
 * Track pose actions for optional per-hand Pico grip calibration.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "dispatch.h"

#define TOUCH "/interaction_profiles/oculus/touch_controller"
#define FRAME "/interaction_profiles/valve/frame_controller_valve"
#define TOUCH_PLUS "/interaction_profiles/meta/touch_controller_plus"
#define NEO3 "/interaction_profiles/bytedance/pico_neo3_controller"
#define PICO4 "/interaction_profiles/bytedance/pico4_controller"
#define PICO4S "/interaction_profiles/bytedance/pico4s_controller"
#define SHORT(p) (strncmp((p), "/interaction_profiles/", 22) ? (p) : (p) + 22)

static struct alias {
    const char *alias, *match;
    XrPath alias_path, game_profile;
} g_alias[] = {
    {NEO3, TOUCH, 0, 0}, {PICO4, TOUCH, 0, 0}, {PICO4S, TOUCH, 0, 0},
    {NEO3, FRAME, 0, 0}, {PICO4, FRAME, 0, 0}, {PICO4S, FRAME, 0, 0},
    {TOUCH, FRAME, 0, 0},
    {NEO3, TOUCH_PLUS, 0, 0}, {PICO4, TOUCH_PLUS, 0, 0}, {PICO4S, TOUCH_PLUS, 0, 0},
};
#define ALIAS_COUNT (sizeof g_alias / sizeof g_alias[0])

static const char *const k_removed[] = {
    "proximity_fb", "input/dpad_up", "input/dpad_down", "input/dpad_left", "input/dpad_right",
    "input/view", "input/bumper", "input/squeeze/touch", "input/menu/touch",
};
static const char *const k_left[][2] = {
    {"/user/hand/right/input/y/touch", "/user/hand/left/input/y/touch"},
    {"/user/hand/right/input/x/touch", "/user/hand/left/input/x/touch"},
    {"/user/hand/right/input/menu/click", "/user/hand/left/input/menu/click"},
    {"/user/hand/right/input/y/click", "/user/hand/left/input/y/click"},
    {"/user/hand/right/input/x/click", "/user/hand/left/input/x/click"},
};

/* Keep the union of accepted suggestions. If a pose might be a different
 * input on any profile, leave it alone. Never infer a binding from the name. */
typedef struct pose_action {
    XrActionSet set;
    XrAction action;
    unsigned hands; /* bit 0: left, bit 1: right */
    bool other;
    struct pose_action *next;
} pose_action;

static pthread_mutex_t g_pose_lock = PTHREAD_MUTEX_INITIALIZER;
static pose_action *g_poses;

static bool track_poses(void)
{
    const XrVector3f *g = xd_cfg.grip_degrees;
    return !xd_cfg.disable_controller_offset &&
           (xd_cfg.verbose || g[0].x || g[0].y || g[0].z || g[1].x || g[1].y || g[1].z) &&
           xd_is_pico_loader();
}

static void forget_poses(XrActionSet set, XrAction action)
{
    pthread_mutex_lock(&g_pose_lock);
    for (pose_action **link = &g_poses; *link;) {
        pose_action *p = *link;
        if ((!set && !action) || (set && p->set == set) || (action && p->action == action)) {
            *link = p->next;
            free(p);
        } else {
            link = &p->next;
        }
    }
    pthread_mutex_unlock(&g_pose_lock);
}

void xd_clear_pose_actions(void)
{
    forget_poses(XR_NULL_HANDLE, XR_NULL_HANDLE);
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrDestroyActionSet(XrActionSet set)
{
    PFN_xrDestroyActionSet fn = NEXT(xrDestroyActionSet);
    XrResult r = fn ? fn(set) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r) && set)
        forget_poses(set, XR_NULL_HANDLE);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrCreateAction(XrActionSet set, const XrActionCreateInfo *info, XrAction *out)
{
    PFN_xrCreateAction fn = NEXT(xrCreateAction);
    XrResult r = fn ? fn(set, info, out) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r) && info && info->actionType == XR_ACTION_TYPE_POSE_INPUT && out &&
        track_poses()) {
        pose_action *p = calloc(1, sizeof *p);
        if (!p)
            return r;
        p->set = set;
        p->action = *out;
        pthread_mutex_lock(&g_pose_lock);
        p->next = g_poses;
        g_poses = p;
        pthread_mutex_unlock(&g_pose_lock);
        xd_vlog("pose action %llx: %s", (unsigned long long)(uintptr_t)*out, info->actionName);
    }
    return r;
}

static void remember_bindings(XrInstance inst, const XrActionSuggestedBinding *bindings, uint32_t count)
{
    if (!track_poses())
        return;
    const char *left = xd_cfg.rotate_aim_instead ? "/user/hand/left/input/aim/pose" : "/user/hand/left/input/grip/pose";
    const char *right = xd_cfg.rotate_aim_instead ? "/user/hand/right/input/aim/pose" : "/user/hand/right/input/grip/pose";
    PFN_xrPathToString to_string = NEXT(xrPathToString);
    if (!to_string)
        return;
    for (uint32_t i = 0; i < count; i++) {
        char path[XR_MAX_PATH_LENGTH];
        uint32_t len;
        if (XR_FAILED(to_string(inst, bindings[i].binding, sizeof path, &len, path)))
            path[0] = 0;
        pthread_mutex_lock(&g_pose_lock);
        for (pose_action *p = g_poses; p; p = p->next) {
            if (p->action != bindings[i].action)
                continue;
            if (!strcmp(path, left))
                p->hands |= 1;
            else if (!strcmp(path, right))
                p->hands |= 2;
            else
                p->other = true;
            xd_vlog("pose binding %llx: %s", (unsigned long long)(uintptr_t)p->action, path);
            break;
        }
        pthread_mutex_unlock(&g_pose_lock);
    }
}

bool xd_grip_rotation(const XrActionSpaceCreateInfo *info, XrVector3f *degrees)
{
    if (!track_poses())
        return false;

    unsigned hands = 0;
    pthread_mutex_lock(&g_pose_lock);
    for (pose_action *p = g_poses; p; p = p->next)
        if (p->action == info->action && !p->other)
            hands = p->hands;
    pthread_mutex_unlock(&g_pose_lock);

    if (hands && info->subactionPath != XR_NULL_PATH) {
        char path[XR_MAX_PATH_LENGTH];
        uint32_t len;
        PFN_xrPathToString to_string = NEXT(xrPathToString);
        if (!to_string || XR_FAILED(to_string(xd_instance(), info->subactionPath, sizeof path, &len, path)))
            return false;
        hands &= !strcmp(path, "/user/hand/left") ? 1u : !strcmp(path, "/user/hand/right") ? 2u : 0u;
    }
    xd_vlog("pose space %llx: %s %s", (unsigned long long)(uintptr_t)info->action,
            hands == 1 ? "left" : hands == 2 ? "right" : "no unique", xd_cfg.rotate_aim_instead ? "aim" : "grip");
    if (hands != 1 && hands != 2)
        return false;
    *degrees = xd_cfg.grip_degrees[hands - 1];
    return degrees->x != 0 || degrees->y != 0 || degrees->z != 0;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrSuggestInteractionProfileBindings(
    XrInstance instance, const XrInteractionProfileSuggestedBinding *suggested)
{
    PFN_xrSuggestInteractionProfileBindings fn = NEXT(xrSuggestInteractionProfileBindings);
    PFN_xrPathToString to_string = NEXT(xrPathToString);
    PFN_xrStringToPath to_path = NEXT(xrStringToPath);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    if (!suggested || !to_string || !to_path || (suggested->countSuggestedBindings && !suggested->suggestedBindings))
        return fn(instance, suggested);

    char profile[XR_MAX_PATH_LENGTH] = "", path[XR_MAX_PATH_LENGTH];
    uint32_t len = 0;
    to_string(instance, suggested->interactionProfile, sizeof profile, &len, profile);

    if (xd_cfg.controllers_only && (!strcmp(profile, "/interaction_profiles/microsoft/hand_interaction") ||
                                    !strcmp(profile, "/interaction_profiles/ext/hand_interaction_ext")))
        return XR_ERROR_PATH_UNSUPPORTED;

    uint32_t n = suggested->countSuggestedBindings, kept = 0, moved = 0;
    XrActionSuggestedBinding *b = calloc(n ? n : 1, sizeof *b);
    if (!b)
        return XR_ERROR_OUT_OF_MEMORY;
    for (uint32_t i = 0; i < n; i++) {
        XrActionSuggestedBinding one = suggested->suggestedBindings[i];
        if (XR_FAILED(to_string(instance, one.binding, sizeof path, &len, path))) {
            b[kept++] = one;
            continue;
        }
        if (xd_cfg.verbose && strstr(path, "/output/haptic"))
            xd_vlog("haptic binding %llx: %s (%s)", (unsigned long long)(uintptr_t)one.action, path, SHORT(profile));
        bool removed = false;
        for (size_t k = 0; k < sizeof k_removed / sizeof k_removed[0] && !removed; k++)
            removed = strstr(path, k_removed[k]) != NULL;
        if (removed) {
            char key[96];
            snprintf(key, sizeof key, "rm:%.40s:%.40s", SHORT(profile), path);
            if (xd_first(key))
                xd_log(XD_INFO, "bindings: %s: %s removed (no such input on Touch)", profile, path);
            continue;
        }
        for (size_t k = 0; k < sizeof k_left / sizeof k_left[0]; k++)
            if (strstr(path, k_left[k][0]) && XR_SUCCEEDED(to_path(instance, k_left[k][1], &one.binding))) {
                moved++;
                break;
            }
        b[kept++] = one;
    }

    XrInteractionProfileSuggestedBinding copy = *suggested;
    copy.suggestedBindings = b;
    copy.countSuggestedBindings = kept;
    bool alias_ok = false;
    char aliases[512] = "";
    size_t used = 0;
    for (size_t i = 0; i < ALIAS_COUNT; i++) {
        struct alias *a = &g_alias[i];
        if (!strcasestr(profile, a->match))
            continue;
        a->game_profile = suggested->interactionProfile;
        if (XR_FAILED(to_path(instance, a->alias, &a->alias_path)))
            continue;
        XrInteractionProfileSuggestedBinding as = copy;
        as.interactionProfile = a->alias_path;
        XrResult r = fn(instance, &as);
        alias_ok |= XR_SUCCEEDED(r);
        int w = snprintf(aliases + used, sizeof aliases - used, " %s=%s", a->alias + 22, XR_SUCCEEDED(r) ? "ok" : "no");
        if (w > 0 && used + (size_t)w < sizeof aliases)
            used += (size_t)w;
    }
    XrResult r = fn(instance, &copy);
    if (alias_ok || XR_SUCCEEDED(r))
        remember_bindings(instance, b, kept);
    free(b);
    char key[96];
    snprintf(key, sizeof key, "suggest:%.60s:%d", profile, r);
    if (xd_first(key))
        xd_log(XD_INFO, "bindings: %s: %u of %u kept, %u moved to the left hand -> %s; aliases:%s", profile, kept, n,
               moved, xd_result_name(r), *aliases ? aliases : " none");
    return alias_ok ? XR_SUCCESS : r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrGetCurrentInteractionProfile(XrSession session, XrPath user,
                                                                       XrInteractionProfileState *state)
{
    PFN_xrGetCurrentInteractionProfile fn = NEXT(xrGetCurrentInteractionProfile);
    XrResult r = fn ? fn(session, user, state) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (state && state->interactionProfile)
        for (size_t i = 0; i < ALIAS_COUNT; i++)
            if (g_alias[i].alias_path && state->interactionProfile == g_alias[i].alias_path) {
                state->interactionProfile = g_alias[i].game_profile;
                break;
            }
    xd_trace("xrGetCurrentInteractionProfile", r);
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrDestroyAction(XrAction action)
{
    PFN_xrDestroyAction fn = NEXT(xrDestroyAction);
    XrResult r = fn ? fn(action) : XR_ERROR_FUNCTION_UNSUPPORTED;
    if (XR_SUCCEEDED(r) && action)
        forget_poses(XR_NULL_HANDLE, action);
    xd_trace("xrDestroyAction", r);
    return r;
}
