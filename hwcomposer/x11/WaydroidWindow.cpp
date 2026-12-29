/*
 * Copyright (C) 2022 The Waydroid Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "WaydroidWindow.h"

#include <cutils/properties.h>
#include <log/log.h>

#include "xdg-shell-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include <xcb/xcb.h>
#include <xcb/xcb_icccm.h>

namespace vendor::openfde::window::implementation {

OpenfdeWindow::OpenfdeWindow(struct display *display, std::map<std::string, struct window *> *windows)
    : mDisplay(display),mWindows(windows)
{
}

static void releasePointerCaptureLocked(struct display *display) {
    if (!display || !display->pointer_captured) {
        return;
    }

    if (display->xcbconnection) {
        xcb_ungrab_pointer(display->xcbconnection, XCB_CURRENT_TIME);
        xcb_flush(display->xcbconnection);
    }
    display->pointer_captured = false;
    display->capture_window = XCB_NONE;
    ALOGI("X11 pointer capture released");
}

static bool grabPointerCaptureLocked(struct display *display, xcb_window_t target) {
    if (!display || !display->xcbconnection || target == XCB_NONE) {
        return false;
    }

    // Minimal capture: only confine the physical X pointer to the target app
    // window. Do not create a new window, do not select XI2 raw motion, and do
    // not warp the pointer. The original MotionNotify -> INPUT_POINTER path and
    // the Android cursor image installed on this window stay intact.
    const uint16_t eventMask = XCB_EVENT_MASK_BUTTON_PRESS |
                               XCB_EVENT_MASK_BUTTON_RELEASE |
                               XCB_EVENT_MASK_POINTER_MOTION |
                               XCB_EVENT_MASK_ENTER_WINDOW |
                               XCB_EVENT_MASK_LEAVE_WINDOW;
    xcb_grab_pointer_cookie_t cookie = xcb_grab_pointer(
            display->xcbconnection,
            0 /* owner_events */,
            target,
            eventMask,
            XCB_GRAB_MODE_ASYNC,
            XCB_GRAB_MODE_ASYNC,
            target /* confine_to */,
            XCB_CURSOR_NONE /* keep the target window's Android cursor */,
            XCB_CURRENT_TIME);
    xcb_generic_error_t *error = nullptr;
    xcb_grab_pointer_reply_t *reply =
            xcb_grab_pointer_reply(display->xcbconnection, cookie, &error);
    const bool ok = reply && !error && reply->status == XCB_GRAB_STATUS_SUCCESS;
    if (!ok) {
        ALOGE("X11 pointer capture grab failed: status=%d error=%d",
              reply ? reply->status : -1, error ? error->error_code : 0);
    }
    free(reply);
    free(error);
    if (!ok) {
        return false;
    }

    display->pointer_captured = true;
    display->capture_window = target;
    xcb_flush(display->xcbconnection);
    ALOGI("X11 pointer capture acquired: target=%u", target);
    return true;
}


// Methods from ::vendor::waydroid::window::V1_0::IWaydroidWindow follow.
Return<bool> OpenfdeWindow::minimize(const hidl_string& packageName) {
    ALOGE("WaydroidWindow minimize packageName %s", packageName.c_str());

    if(!mWindows || mWindows->size() < 1)
        return false;

    char property[PROPERTY_VALUE_MAX];

   if (!mDisplay->xcbconnection)
        return false;

    property_get("vendor.sys.active_apps", property, "Launcher");
    if (!strcmp(property, "Launcher"))
        return false;

    std::scoped_lock lock(mDisplay->windowsMutex);
    for (auto it = mWindows->begin(); it != mWindows->end(); it++) {
        struct window* window = it->second;
        if (window && window->appID == packageName) {
           ALOGE("minimize window->appID: %s ", window->appID.c_str());
           xcb_intern_atom_cookie_t wm_change_state_cookie = xcb_intern_atom(mDisplay->xcbconnection, 0, strlen("WM_CHANGE_STATE"), "WM_CHANGE_STATE");
            xcb_intern_atom_reply_t *wm_change_state_atom = xcb_intern_atom_reply(mDisplay->xcbconnection, wm_change_state_cookie, NULL);

            if (wm_change_state_atom) {
                xcb_client_message_event_t ev;
                ev.response_type = XCB_CLIENT_MESSAGE;
                ev.format = 32;
                ev.window = window->xcbwindow;
                ev.type = wm_change_state_atom->atom;
                ev.data.data32[0] = XCB_ICCCM_WM_STATE_ICONIC;
                ev.data.data32[1] = 0;
                ev.data.data32[2] = 0;
                ev.data.data32[3] = 0;
                ev.data.data32[4] = 0;
                xcb_send_event(mDisplay->xcbconnection, 0, mDisplay->xcbscreen->root,
                    XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                    (const char *)&ev);
                free(wm_change_state_atom);
            }

            xcb_flush(mDisplay->xcbconnection);
            return true;
        }
    }
    return true;
}

static bool appIdMatchesPointerCapture(const std::string& wanted,
                                       const std::string& appID) {
    if (wanted.empty() || appID.empty()) {
        return false;
    }
    return wanted == appID
            || "openfde." + wanted == appID
            || wanted == "openfde." + appID;
}

// Methods from ::vendor::waydroid::window::V1_1::IWaydroidWindow follow.
Return<void> OpenfdeWindow::setPointerCapture(const hidl_string& packageName, bool enabled) {
    if (!mDisplay || !mWindows || !mDisplay->xcbconnection) {
        return Void();
    }

    char property[PROPERTY_VALUE_MAX];
    std::string windowName = packageName.c_str();
    property_get("vendor.sys.active_apps", property, "Launcher");
    if (!strcmp(property, "Launcher")) {
        windowName = "Launcher";
    }

    std::scoped_lock lock(mDisplay->windowsMutex);
    ALOGI("X11 setPointerCapture: pkg=%s window=%s enabled=%d",
          packageName.c_str(), windowName.c_str(), enabled ? 1 : 0);

    if (!enabled) {
        releasePointerCaptureLocked(mDisplay);
        return Void();
    }

    struct window* target = nullptr;
    for (auto it = mWindows->begin(); it != mWindows->end(); it++) {
        struct window* window = it->second;
        if (window && appIdMatchesPointerCapture(windowName, window->appID)) {
            target = window;
            break;
        }
    }
    if (!target) {
        for (auto it = mWindows->begin(); it != mWindows->end(); it++) {
            struct window* window = it->second;
            if (window && window->isActive) {
                target = window;
                ALOGW("X11 pointer capture fallback to active window: key=%s appID=%s",
                      it->first.c_str(), window->appID.c_str());
                break;
            }
        }
    }
    if (!target) {
        ALOGE("X11 pointer capture: no X window matched window=%s", windowName.c_str());
        return Void();
    }
    ALOGI("X11 pointer capture target: window=%u appID=%s",
          target->xcbwindow, target->appID.c_str());

    if (mDisplay->pointer_captured
            && mDisplay->capture_window == target->xcbwindow) {
        return Void();
    }
    releasePointerCaptureLocked(mDisplay);
    grabPointerCaptureLocked(mDisplay, target->xcbwindow);
    return Void();
}

// Methods from ::vendor::waydroid::window::V1_2::IWaydroidWindow follow.
Return<void> OpenfdeWindow::setIdleInhibit(const hidl_string& task, bool enabled) {
    char property[PROPERTY_VALUE_MAX];
    std::string taskID = task;

    if (enabled)
        return Void();

    property_get("vendor.sys.active_apps", property, "Launcher");
    if (!strcmp(property, "Launcher"))
        taskID = "0";

    return Void();
}

}  // namespace vendor::waydroid::window::implementation

void release_pointer_capture(struct display *display) {
    if (!display) {
        return;
    }
    std::scoped_lock lock(display->windowsMutex);
    if (!display->pointer_captured) {
        return;
    }
    if (display->xcbconnection) {
        xcb_ungrab_pointer(display->xcbconnection, XCB_CURRENT_TIME);
        xcb_flush(display->xcbconnection);
    }
    display->pointer_captured = false;
    display->capture_window = XCB_NONE;
    ALOGI("X11 pointer capture released");
}

void release_pointer_capture_for_window_locked(struct display *display,
                                               xcb_window_t window) {
    if (!display || !display->pointer_captured
            || display->capture_window != window) {
        return;
    }
    if (display->xcbconnection) {
        xcb_ungrab_pointer(display->xcbconnection, XCB_CURRENT_TIME);
        xcb_flush(display->xcbconnection);
    }
    display->pointer_captured = false;
    display->capture_window = XCB_NONE;
    ALOGI("X11 pointer capture released for destroyed window=%u", window);
}
