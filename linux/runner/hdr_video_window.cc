#include "hdr_video_window.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gdk/gdkwayland.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <unistd.h>

#include "color-management-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

namespace {

// Set on the window while the video is under it; the CSS in
// moonfin_hdr_video_prepare_window clears the background for it.
constexpr char kUnderlayClass[] = "moonfin-video-underlay";

// What the output takes, from the window's preferred image description.
struct Output {
  bool hdr = false;
  // In 0.0001 cd/m², as the protocol counts minimum luminance.
  uint32_t min = 0;
  uint32_t peak = 0;

  bool operator==(const Output& other) const {
    return hdr == other.hdr && min == other.min && peak == other.peak;
  }
  bool operator!=(const Output& other) const { return !(*this == other); }
};

// The parts of the preferred description that decide the output.
struct Preferred {
  bool has_tf = false;
  uint32_t tf = 0;
  bool has_luminances = false;
  uint32_t max = 0;
  uint32_t reference = 0;
  bool has_target = false;
  uint32_t target_min = 0;
  uint32_t target_max = 0;

  // HDR when the output wants an HDR transfer function, or when its target
  // goes well above SDR white: a compositor in HDR mode can prefer gamma 2.2
  // with an extended range instead of PQ.
  Output ToOutput() const {
    const uint32_t ref = has_luminances ? reference : 203;
    const uint32_t peak = has_target ? target_max : (has_luminances ? max : 0);
    const bool hdr_tf =
        has_tf && (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ ||
                   tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG);
    if (!hdr_tf && peak <= ref * 3 / 2) return Output{};
    Output output;
    output.hdr = true;
    output.min = has_target ? target_min : 50;
    output.peak = peak > ref ? peak : 1000;
    return output;
  }
};

struct VideoSurface {
  GtkWidget* window = nullptr;
  GtkWidget* view = nullptr;

  wl_display* display = nullptr;
  // A queue of our own, so GDK never dispatches (or swallows) these events.
  wl_event_queue* queue = nullptr;
  wl_display* display_wrapper = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_subcompositor* subcompositor = nullptr;
  wp_viewporter* viewporter = nullptr;
  wp_color_manager_v1* manager = nullptr;

  wl_surface* parent = nullptr;
  wl_surface* surface = nullptr;
  wl_subsurface* subsurface = nullptr;
  wp_viewport* viewport = nullptr;
  wp_color_management_surface_v1* color_surface = nullptr;
  wp_color_management_surface_feedback_v1* feedback = nullptr;

  // What the compositor offers.
  bool parametric = false;
  bool mastering = false;
  bool perceptual = false;
  bool pq = false;
  bool bt2020 = false;

  // Filled by queue dispatch, only ever on the thread doing the dispatching.
  int description_state = 0;  // 0 pending, 1 ready, -1 failed
  Preferred preferred;
  bool info_done = false;
  bool preferred_changed = false;

  // Main thread only.
  int position_x = INT32_MIN;
  int position_y = INT32_MIN;
  bool rendering = false;
  FlMethodCall* pending_attach = nullptr;
  FlMethodCall* pending_detach = nullptr;
  guint detach_timeout = 0;
  // A render thread that would not stop keeps this struct alive.
  bool abandoned = false;

  // Shared with the render thread, under |mutex|.
  std::mutex mutex;
  std::condition_variable wake;
  int buffer_width = 0;
  int buffer_height = 0;
  int logical_width = 0;
  int logical_height = 0;
  int scale = 1;
  bool visible = false;
  bool redraw = false;
  bool quit = false;
  // Set when mpv's target-* options may have been overwritten (a custom
  // mpv.conf applied over them), so the thread sets them again.
  bool retarget = false;
  std::thread thread;
  mpv_handle* mpv = nullptr;
};

FlMethodChannel* g_channel = nullptr;
VideoSurface* g_surface = nullptr;
FlView* g_view = nullptr;
GtkWindow* g_window = nullptr;

// --- Wayland listeners -------------------------------------------------------

void OnGlobal(void* data, wl_registry* registry, uint32_t name,
              const char* interface, uint32_t version) {
  auto* s = static_cast<VideoSurface*>(data);
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    s->compositor = static_cast<wl_compositor*>(
        wl_registry_bind(registry, name, &wl_compositor_interface,
                         version < 4 ? version : 4));
  } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
    s->subcompositor = static_cast<wl_subcompositor*>(
        wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
  } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
    s->viewporter = static_cast<wp_viewporter*>(
        wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
  } else if (strcmp(interface, wp_color_manager_v1_interface.name) == 0) {
    s->manager = static_cast<wp_color_manager_v1*>(
        wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1));
  }
}

void OnGlobalRemove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {OnGlobal, OnGlobalRemove};

void OnSupportedIntent(void* data, wp_color_manager_v1*, uint32_t intent) {
  if (intent == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) {
    static_cast<VideoSurface*>(data)->perceptual = true;
  }
}

void OnSupportedFeature(void* data, wp_color_manager_v1*, uint32_t feature) {
  auto* s = static_cast<VideoSurface*>(data);
  if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) s->parametric = true;
  if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES) {
    s->mastering = true;
  }
}

void OnSupportedTf(void* data, wp_color_manager_v1*, uint32_t tf) {
  if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) {
    static_cast<VideoSurface*>(data)->pq = true;
  }
}

void OnSupportedPrimaries(void* data, wp_color_manager_v1*,
                          uint32_t primaries) {
  if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020) {
    static_cast<VideoSurface*>(data)->bt2020 = true;
  }
}

void OnManagerDone(void*, wp_color_manager_v1*) {}

const wp_color_manager_v1_listener kManagerListener = {
    OnSupportedIntent, OnSupportedFeature, OnSupportedTf,
    OnSupportedPrimaries, OnManagerDone,
};

void OnPreferredChanged(void* data, wp_color_management_surface_feedback_v1*,
                        uint32_t) {
  static_cast<VideoSurface*>(data)->preferred_changed = true;
}

void OnPreferredChanged2(void* data,
                         wp_color_management_surface_feedback_v1* feedback,
                         uint32_t, uint32_t identity_lo) {
  OnPreferredChanged(data, feedback, identity_lo);
}

const wp_color_management_surface_feedback_v1_listener kFeedbackListener = {
    OnPreferredChanged,
    OnPreferredChanged2,
};

void OnDescriptionFailed(void* data, wp_image_description_v1*, uint32_t cause,
                         const char* message) {
  g_warning("HDR video: image description failed (%u): %s", cause,
            message ? message : "");
  static_cast<VideoSurface*>(data)->description_state = -1;
}

void OnDescriptionReady(void* data, wp_image_description_v1*, uint32_t) {
  static_cast<VideoSurface*>(data)->description_state = 1;
}

void OnDescriptionReady2(void* data, wp_image_description_v1* description,
                         uint32_t, uint32_t identity_lo) {
  OnDescriptionReady(data, description, identity_lo);
}

const wp_image_description_v1_listener kDescriptionListener = {
    OnDescriptionFailed,
    OnDescriptionReady,
    OnDescriptionReady2,
};

void OnInfoDone(void* data, wp_image_description_info_v1*) {
  static_cast<VideoSurface*>(data)->info_done = true;
}
void OnInfoIcc(void*, wp_image_description_info_v1*, int32_t icc, uint32_t) {
  close(icc);
}
void OnInfoPrimaries(void*, wp_image_description_info_v1*, int32_t, int32_t,
                     int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {}
void OnInfoPrimariesNamed(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTfPower(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTfNamed(void* data, wp_image_description_info_v1*, uint32_t tf) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_tf = true;
  preferred.tf = tf;
}
void OnInfoLuminances(void* data, wp_image_description_info_v1*, uint32_t,
                      uint32_t max_lum, uint32_t reference_lum) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_luminances = true;
  preferred.max = max_lum;
  preferred.reference = reference_lum;
}
void OnInfoTargetPrimaries(void*, wp_image_description_info_v1*, int32_t,
                           int32_t, int32_t, int32_t, int32_t, int32_t,
                           int32_t, int32_t) {}
void OnInfoTargetLuminance(void* data, wp_image_description_info_v1*,
                           uint32_t min_lum, uint32_t max_lum) {
  auto& preferred = static_cast<VideoSurface*>(data)->preferred;
  preferred.has_target = true;
  preferred.target_min = min_lum;
  preferred.target_max = max_lum;
}
void OnInfoTargetMaxCll(void*, wp_image_description_info_v1*, uint32_t) {}
void OnInfoTargetMaxFall(void*, wp_image_description_info_v1*, uint32_t) {}

const wp_image_description_info_v1_listener kInfoListener = {
    OnInfoDone,         OnInfoIcc,          OnInfoPrimaries,
    OnInfoPrimariesNamed, OnInfoTfPower,    OnInfoTfNamed,
    OnInfoLuminances,   OnInfoTargetPrimaries, OnInfoTargetLuminance,
    OnInfoTargetMaxCll, OnInfoTargetMaxFall,
};

// --- Color management (render thread while it runs) -----------------------

bool Roundtrip(VideoSurface* s) {
  return wl_display_roundtrip_queue(s->display, s->queue) >= 0;
}

// Waits for the ready/failed event of the description just created.
bool WaitDescription(VideoSurface* s) {
  for (int i = 0; i < 10 && s->description_state == 0; i++) {
    if (!Roundtrip(s)) return false;
  }
  return s->description_state == 1;
}

// The output the window's preferred description asks for, or SDR when it
// cannot be read.
Output QueryOutput(VideoSurface* s) {
  if (s->feedback == nullptr) return Output{};
  s->description_state = 0;
  wp_image_description_v1* description =
      wp_color_management_surface_feedback_v1_get_preferred(s->feedback);
  wp_image_description_v1_add_listener(description, &kDescriptionListener, s);
  if (!WaitDescription(s)) {
    wp_image_description_v1_destroy(description);
    return Output{};
  }
  s->preferred = Preferred{};
  s->info_done = false;
  wp_image_description_info_v1* info =
      wp_image_description_v1_get_information(description);
  wp_image_description_info_v1_add_listener(info, &kInfoListener, s);
  for (int i = 0; i < 10 && !s->info_done; i++) {
    if (!Roundtrip(s)) break;
  }
  // The info object is destroyed by the compositor after `done`.
  wp_image_description_v1_destroy(description);
  return s->preferred.ToOutput();
}

// Properties are set asynchronously: the render thread must never wait on the
// mpv core (see mpv/render.h).
void MpvSet(VideoSurface* s, const char* name, const std::string& value) {
  const char* data = value.c_str();
  mpv_set_property_async(s->mpv, 0, name, MPV_FORMAT_STRING, &data);
}

bool TagPq(VideoSurface* s, const Output& output) {
  if (s->color_surface == nullptr) return false;
  wp_image_description_creator_params_v1* params =
      wp_color_manager_v1_create_parametric_creator(s->manager);
  wp_image_description_creator_params_v1_set_tf_named(
      params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
  wp_image_description_creator_params_v1_set_primaries_named(
      params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
  // mpv renders for this peak, so the compositor has nothing to tone map.
  // Without it the compositor reads the surface as reaching 10000 nits and
  // compresses everything below its own peak.
  if (s->mastering) {
    wp_image_description_creator_params_v1_set_mastering_luminance(
        params, output.min, output.peak);
    wp_image_description_creator_params_v1_set_max_cll(params, output.peak);
  }
  s->description_state = 0;
  wp_image_description_v1* description =
      wp_image_description_creator_params_v1_create(params);
  wp_image_description_v1_add_listener(description, &kDescriptionListener, s);
  if (!WaitDescription(s)) {
    wp_image_description_v1_destroy(description);
    return false;
  }
  wp_color_management_surface_v1_set_image_description(
      s->color_surface, description,
      WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
  wp_image_description_v1_destroy(description);

  MpvSet(s, "target-trc", "pq");
  MpvSet(s, "target-prim", "bt.2020");
  MpvSet(s, "target-peak", std::to_string(output.peak));
  return true;
}

void TagSdr(VideoSurface* s) {
  if (s->color_surface != nullptr) {
    wp_color_management_surface_v1_unset_image_description(s->color_surface);
  }
  MpvSet(s, "target-trc", "auto");
  MpvSet(s, "target-prim", "auto");
  MpvSet(s, "target-peak", "auto");
}

// --- Main-thread notifications --------------------------------------------

struct OutputNotice {
  bool hdr;
  uint32_t peak;
};

gboolean SendOutputChanged(gpointer data) {
  auto* notice = static_cast<OutputNotice*>(data);
  if (g_channel != nullptr) {
    g_autoptr(FlValue) args = fl_value_new_map();
    fl_value_set_string_take(args, "hdr", fl_value_new_bool(notice->hdr));
    fl_value_set_string_take(args, "peak", fl_value_new_int(notice->peak));
    fl_method_channel_invoke_method(g_channel, "outputChanged", args, nullptr,
                                    nullptr, nullptr);
  }
  delete notice;
  return G_SOURCE_REMOVE;
}

void RespondBool(FlMethodCall* call, bool value) {
  g_autoptr(FlValue) result = fl_value_new_bool(value);
  g_autoptr(FlMethodResponse) response =
      FL_METHOD_RESPONSE(fl_method_success_response_new(result));
  fl_method_call_respond(call, response, nullptr);
}

struct StartedNotice {
  VideoSurface* surface;
  bool ok;
};

gboolean OnRenderStarted(gpointer data) {
  auto* notice = static_cast<StartedNotice*>(data);
  VideoSurface* s = notice->surface;
  if (s->pending_attach != nullptr) {
    RespondBool(s->pending_attach, notice->ok);
    g_object_unref(s->pending_attach);
    s->pending_attach = nullptr;
  }
  delete notice;
  return G_SOURCE_REMOVE;
}

gboolean OnRenderStopped(gpointer data) {
  auto* s = static_cast<VideoSurface*>(data);
  if (s->thread.joinable()) s->thread.join();
  s->rendering = false;
  if (s->pending_attach != nullptr) {
    RespondBool(s->pending_attach, false);
    g_object_unref(s->pending_attach);
    s->pending_attach = nullptr;
  }
  if (s->detach_timeout != 0) {
    g_source_remove(s->detach_timeout);
    s->detach_timeout = 0;
  }
  if (s->pending_detach != nullptr) {
    RespondBool(s->pending_detach, true);
    g_object_unref(s->pending_detach);
    s->pending_detach = nullptr;
  }
  return G_SOURCE_REMOVE;
}

// The render thread is stuck: answer the detach with false, so the caller
// leaves the core alone instead of waiting on it.
gboolean OnDetachTimeout(gpointer data) {
  auto* s = static_cast<VideoSurface*>(data);
  s->detach_timeout = 0;
  if (s->pending_detach != nullptr) {
    g_warning("HDR video: the render thread did not stop");
    RespondBool(s->pending_detach, false);
    g_object_unref(s->pending_detach);
    s->pending_detach = nullptr;
  }
  return G_SOURCE_REMOVE;
}

// --- Render thread -----------------------------------------------------------

using GetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLint*);

EGLDisplay OpenEglDisplay(wl_display* display) {
  auto get = reinterpret_cast<GetPlatformDisplay>(
      eglGetProcAddress("eglGetPlatformDisplay"));
  if (get == nullptr) {
    get = reinterpret_cast<GetPlatformDisplay>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
  }
  if (get == nullptr) return EGL_NO_DISPLAY;
  return get(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
}

// 10 bits per channel when the driver offers it, 8 otherwise.
EGLConfig ChooseConfig(EGLDisplay display, int* depth) {
  for (int bits : {10, 8}) {
    const EGLint attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE,     bits,           EGL_GREEN_SIZE,      bits,
        EGL_BLUE_SIZE,    bits,           EGL_ALPHA_SIZE,      0,
        EGL_NONE,
    };
    EGLConfig configs[64];
    EGLint count = 0;
    if (!eglChooseConfig(display, attribs, configs, 64, &count)) continue;
    for (EGLint i = 0; i < count; i++) {
      EGLint red = 0;
      eglGetConfigAttrib(display, configs[i], EGL_RED_SIZE, &red);
      if (red == bits) {
        *depth = bits;
        return configs[i];
      }
    }
  }
  return nullptr;
}

void* GetProcAddress(void*, const char* name) {
  return reinterpret_cast<void*>(eglGetProcAddress(name));
}

void OnMpvUpdate(void* data) {
  auto* s = static_cast<VideoSurface*>(data);
  std::lock_guard<std::mutex> lock(s->mutex);
  s->redraw = true;
  s->wake.notify_one();
}

void RenderThread(VideoSurface* s) {
  EGLDisplay display = OpenEglDisplay(s->display);
  EGLint major = 0, minor = 0;
  EGLContext context = EGL_NO_CONTEXT;
  EGLSurface egl_surface = EGL_NO_SURFACE;
  wl_egl_window* egl_window = nullptr;
  mpv_render_context* render = nullptr;
  int depth = 8;
  int width = 1, height = 1;
  bool ok = false;

  // The EGLDisplay is GDK's as well, so it is initialized but never
  // terminated here.
  if (display != EGL_NO_DISPLAY && eglInitialize(display, &major, &minor) &&
      eglBindAPI(EGL_OPENGL_API)) {
    EGLConfig config = ChooseConfig(display, &depth);
    if (config != nullptr) {
      context = eglCreateContext(display, config, EGL_NO_CONTEXT, nullptr);
      {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (s->buffer_width > 0 && s->buffer_height > 0) {
          width = s->buffer_width;
          height = s->buffer_height;
        }
      }
      egl_window = wl_egl_window_create(s->surface, width, height);
      if (context != EGL_NO_CONTEXT && egl_window != nullptr) {
        egl_surface = eglCreateWindowSurface(
            display, config, reinterpret_cast<EGLNativeWindowType>(egl_window),
            nullptr);
      }
    }
  }
  if (egl_surface != EGL_NO_SURFACE &&
      eglMakeCurrent(display, egl_surface, egl_surface, context)) {
    // A swap that waits for the frame callback reads the Wayland socket on
    // this thread, which takes GDK's events off it too. They land in GDK's
    // queue without waking its main loop, so the window (and Flutter's vsync)
    // stalls until some other event comes in. mpv paces frames itself.
    eglSwapInterval(display, 0);
    mpv_opengl_init_params gl_params{GetProcAddress, nullptr};
    int advanced = 1;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_params},
        // VA-API interop needs the display the context lives on.
        {MPV_RENDER_PARAM_WL_DISPLAY, s->display},
        {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    int error = mpv_render_context_create(&render, s->mpv, params);
    if (error >= 0) {
      ok = true;
    } else {
      g_warning("HDR video: mpv render context failed: %s",
                mpv_error_string(error));
      render = nullptr;
    }
  } else {
    g_warning("HDR video: EGL setup failed (0x%x)", eglGetError());
  }

  g_message("HDR video: render thread %s, EGL %d.%d, %d-bit",
            ok ? "up" : "FAILED", major, minor, depth);
  if (ok) {
    mpv_render_context_set_update_callback(render, OnMpvUpdate, s);
    if (depth > 8) MpvSet(s, "dither-depth", std::to_string(depth));
  }
  g_idle_add(OnRenderStarted, new StartedNotice{s, ok});

  bool have_output = false;
  Output preferred;
  Output applied;
  bool resized = true;
  bool mapped = false;
  int swaps = 0;
  auto apply = [&](bool query) {
    if (query || !have_output) preferred = QueryOutput(s);
    Output wanted = preferred;
    if (!(wanted.hdr && TagPq(s, wanted))) {
      wanted = Output{};
      TagSdr(s);
    }
    g_message("HDR video: output %s, peak %u", wanted.hdr ? "HDR" : "SDR",
              wanted.peak);
    if (!have_output || wanted != applied) {
      g_idle_add(SendOutputChanged, new OutputNotice{wanted.hdr, wanted.peak});
    }
    applied = wanted;
    have_output = true;
  };
  if (ok) apply(true);
  // Debugging aid: MOONFIN_HDR_MPV_LOG=<path> writes mpv's own log there.
  if (ok && g_getenv("MOONFIN_HDR_MPV_LOG") != nullptr) {
    MpvSet(s, "log-file", g_getenv("MOONFIN_HDR_MPV_LOG"));
  }
  int wakeups = 0, frames = 0;
  auto last_report = std::chrono::steady_clock::now();

  // What the surface was last sized to, apart from the buffer itself: a
  // scale change can keep the same buffer size.
  int dest_width = 0, dest_height = 0, dest_scale = 0;
  while (ok) {
    bool visible, retarget;
    int logical_width, logical_height, scale;
    {
      std::unique_lock<std::mutex> lock(s->mutex);
      // Woken by mpv for frames; the timeout keeps the Wayland events (an
      // output switching HDR on or off) handled while paused.
      s->wake.wait_for(lock, std::chrono::milliseconds(500),
                       [s] { return s->redraw || s->quit; });
      if (s->quit) break;
      s->redraw = false;
      retarget = s->retarget;
      s->retarget = false;
      visible = s->visible;
      logical_width = s->logical_width;
      logical_height = s->logical_height;
      scale = s->scale;
      if (s->buffer_width > 0 && s->buffer_height > 0 &&
          (s->buffer_width != width || s->buffer_height != height)) {
        width = s->buffer_width;
        height = s->buffer_height;
        wl_egl_window_resize(egl_window, width, height, 0, 0);
        resized = true;
      }
    }
    if (logical_width > 0 && logical_height > 0 &&
        (logical_width != dest_width || logical_height != dest_height ||
         scale != dest_scale)) {
      if (s->viewport != nullptr) {
        wp_viewport_set_destination(s->viewport, logical_width, logical_height);
      } else {
        wl_surface_set_buffer_scale(s->surface, scale);
      }
      dest_width = logical_width;
      dest_height = logical_height;
      dest_scale = scale;
      resized = true;
    }

    wl_display_dispatch_queue_pending(s->display, s->queue);
    if (s->preferred_changed) {
      s->preferred_changed = false;
      apply(true);
      resized = true;
    } else if (retarget) {
      apply(false);
    }

    // Required after every update callback under advanced control.
    const uint64_t flags = mpv_render_context_update(render);
    const bool new_frame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;
    wakeups++;
    if (new_frame) frames++;
    if (std::chrono::steady_clock::now() - last_report >
        std::chrono::seconds(5)) {
      last_report = std::chrono::steady_clock::now();
      g_message("HDR video: 5s: %d wakeups, %d frames, %d swaps, visible %d",
                wakeups, frames, swaps, visible);
      wakeups = frames = 0;
    }

    if (!visible || logical_width <= 0) {
      // mpv holds a frame nobody takes for a while before dropping it, which
      // stalls playback; skipping takes it without drawing.
      if (new_frame) {
        int skip = 1;
        mpv_render_param skip_params[] = {
            {MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        if (mpv_render_context_render(render, skip_params) >= 0) {
          mpv_render_context_report_swap(render);
        }
      }
      // A hidden surface gets no frame callbacks, so a swap would wait
      // forever; unmapping also keeps a stale frame from showing later.
      if (mapped) {
        wl_surface_attach(s->surface, nullptr, 0, 0);
        wl_surface_commit(s->surface);
        wl_display_flush(s->display);
        mapped = false;
      }
      resized = true;
      continue;
    }
    if (!new_frame && !resized) continue;

    mpv_opengl_fbo fbo{0, width, height, 0};
    int flip_y = 1;
    mpv_render_param render_params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    if (mpv_render_context_render(render, render_params) < 0) continue;
    if (!eglSwapBuffers(display, egl_surface)) {
      g_warning("HDR video: swap failed (0x%x)", eglGetError());
      continue;
    }
    mpv_render_context_report_swap(render);
    if (!mapped || ++swaps % 600 == 0) {
      g_message("HDR video: swap %d, %dx%d", swaps, width, height);
    }
    mapped = true;
    resized = false;
  }

  if (render != nullptr) {
    TagSdr(s);
    mpv_render_context_set_update_callback(render, nullptr, nullptr);
    mpv_render_context_free(render);
  }
  if (display != EGL_NO_DISPLAY) {
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (egl_surface != EGL_NO_SURFACE) eglDestroySurface(display, egl_surface);
    if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
  }
  if (egl_window != nullptr) wl_egl_window_destroy(egl_window);
  wl_surface_attach(s->surface, nullptr, 0, 0);
  wl_surface_commit(s->surface);
  wl_display_flush(s->display);
  eglReleaseThread();
  g_idle_add(OnRenderStopped, s);
}

// --- Surface lifetime (main thread) ---------------------------------------

void SetUnderlay(bool on) {
  GtkStyleContext* style = gtk_widget_get_style_context(GTK_WIDGET(g_window));
  GdkRGBA color = {0, 0, 0, on ? 0.0 : 1.0};
  fl_view_set_background_color(g_view, &color);
  if (on) {
    gtk_style_context_add_class(style, kUnderlayClass);
  } else {
    gtk_style_context_remove_class(style, kUnderlayClass);
  }
  gtk_widget_queue_draw(GTK_WIDGET(g_window));
}

VideoSurface* CreateSurface() {
  GdkDisplay* gdk_display = gtk_widget_get_display(GTK_WIDGET(g_window));
  GdkWindow* gdk_window = gtk_widget_get_window(GTK_WIDGET(g_window));
  if (!GDK_IS_WAYLAND_DISPLAY(gdk_display) || gdk_window == nullptr) {
    return nullptr;
  }

  auto* s = new VideoSurface();
  s->window = GTK_WIDGET(g_window);
  s->view = GTK_WIDGET(g_view);
  s->display = gdk_wayland_display_get_wl_display(gdk_display);
  s->parent = gdk_wayland_window_get_wl_surface(gdk_window);

  s->queue = wl_display_create_queue(s->display);
  s->display_wrapper =
      static_cast<wl_display*>(wl_proxy_create_wrapper(s->display));
  wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(s->display_wrapper),
                     s->queue);
  s->registry = wl_display_get_registry(s->display_wrapper);
  wl_registry_add_listener(s->registry, &kRegistryListener, s);
  Roundtrip(s);

  // Without a viewport the surface scales with wl_surface.set_buffer_scale,
  // which needs version 3.
  if (s->compositor == nullptr || s->subcompositor == nullptr ||
      s->parent == nullptr ||
      (s->viewporter == nullptr &&
       wl_proxy_get_version(reinterpret_cast<wl_proxy*>(s->compositor)) < 3)) {
    g_warning("HDR video: the compositor lacks subsurfaces");
    // Nothing that needs a careful teardown exists yet.
    if (s->compositor) wl_compositor_destroy(s->compositor);
    if (s->subcompositor) wl_subcompositor_destroy(s->subcompositor);
    if (s->viewporter) wp_viewporter_destroy(s->viewporter);
    if (s->manager) wp_color_manager_v1_destroy(s->manager);
    wl_registry_destroy(s->registry);
    wl_proxy_wrapper_destroy(s->display_wrapper);
    wl_event_queue_destroy(s->queue);
    delete s;
    return nullptr;
  }
  if (s->manager != nullptr) {
    wp_color_manager_v1_add_listener(s->manager, &kManagerListener, s);
    Roundtrip(s);
  }

  s->surface = wl_compositor_create_surface(s->compositor);
  // Input belongs to the Flutter view above.
  wl_region* empty = wl_compositor_create_region(s->compositor);
  wl_surface_set_input_region(s->surface, empty);
  wl_region_destroy(empty);
  if (s->viewporter != nullptr) {
    s->viewport = wp_viewporter_get_viewport(s->viewporter, s->surface);
  }
  s->subsurface =
      wl_subcompositor_get_subsurface(s->subcompositor, s->surface, s->parent);
  wl_subsurface_place_below(s->subsurface, s->parent);
  wl_subsurface_set_desync(s->subsurface);

  if (s->manager != nullptr && s->parametric && s->perceptual && s->pq &&
      s->bt2020) {
    s->color_surface = wp_color_manager_v1_get_surface(s->manager, s->surface);
    // The window's preferred description: the subsurface is on the same
    // output, and the window is already mapped there.
    s->feedback =
        wp_color_manager_v1_get_surface_feedback(s->manager, s->parent);
    wp_color_management_surface_feedback_v1_add_listener(
        s->feedback, &kFeedbackListener, s);
  } else {
    g_message("HDR video: the compositor can't take PQ/BT.2020, video stays SDR");
  }
  return s;
}

void StopRendering(VideoSurface* s) {
  if (!s->rendering) return;
  std::lock_guard<std::mutex> lock(s->mutex);
  s->quit = true;
  s->wake.notify_one();
}

// Returns false when the render thread had to be left running: it still uses
// the mpv core, which must then outlive it.
bool DestroySurface(VideoSurface* s) {
  if (s->rendering) {
    StopRendering(s);
    // A swap can wait on the compositor releasing a buffer; give it a moment,
    // and leave the thread behind rather than hang the UI.
    for (int i = 0; i < 100 && s->rendering; i++) {
      g_main_context_iteration(nullptr, FALSE);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (s->rendering) {
      g_warning("HDR video: the render thread did not stop");
      s->thread.detach();
      s->abandoned = true;
      return false;
    }
  }
  if (s->detach_timeout != 0) g_source_remove(s->detach_timeout);
  if (s->feedback) wp_color_management_surface_feedback_v1_destroy(s->feedback);
  if (s->color_surface) wp_color_management_surface_v1_destroy(s->color_surface);
  if (s->viewport) wp_viewport_destroy(s->viewport);
  wl_subsurface_destroy(s->subsurface);
  wl_surface_destroy(s->surface);
  if (s->manager) wp_color_manager_v1_destroy(s->manager);
  if (s->viewporter) wp_viewporter_destroy(s->viewporter);
  wl_subcompositor_destroy(s->subcompositor);
  wl_compositor_destroy(s->compositor);
  wl_registry_destroy(s->registry);
  wl_proxy_wrapper_destroy(s->display_wrapper);
  wl_display_flush(s->display);
  wl_event_queue_destroy(s->queue);
  delete s;
  return true;
}

// Geometry arrives in physical pixels relative to the Flutter view, as on
// Windows. The subsurface is placed in the window surface's logical
// coordinates, past the client-side decorations GTK draws.
void SetGeometry(VideoSurface* s, int x, int y, int width, int height) {
  const int scale = MAX(gtk_widget_get_scale_factor(s->view), 1);
  gint view_x = 0, view_y = 0;
  gtk_widget_translate_coordinates(s->view, s->window, 0, 0, &view_x, &view_y);
  const int position_x = view_x + x / scale;
  const int position_y = view_y + y / scale;
  if (position_x != s->position_x || position_y != s->position_y) {
    s->position_x = position_x;
    s->position_y = position_y;
    wl_subsurface_set_position(s->subsurface, position_x, position_y);
    // The position applies with the window surface's next commit.
    gtk_widget_queue_draw(s->view);
  }
  g_message("HDR video: geometry %d,%d %dx%d px, scale %d, at %d,%d", x, y,
            width, height, scale, position_x, position_y);
  std::lock_guard<std::mutex> lock(s->mutex);
  s->scale = scale;
  s->logical_width = MAX(width / scale, 1);
  s->logical_height = MAX(height / scale, 1);
  if (s->viewport != nullptr) {
    s->buffer_width = MAX(width, 1);
    s->buffer_height = MAX(height, 1);
  } else {
    // wl_surface.set_buffer_scale needs a buffer that divides evenly.
    s->buffer_width = s->logical_width * scale;
    s->buffer_height = s->logical_height * scale;
  }
  s->redraw = true;
  s->wake.notify_one();
}

// --- Channel ------------------------------------------------------------------

int64_t ArgInt(FlValue* args, const char* key) {
  FlValue* value = args != nullptr && fl_value_get_type(args) == FL_VALUE_TYPE_MAP
                       ? fl_value_lookup_string(args, key)
                       : nullptr;
  return value != nullptr && fl_value_get_type(value) == FL_VALUE_TYPE_INT
             ? fl_value_get_int(value)
             : 0;
}

bool ArgBool(FlValue* args, const char* key) {
  FlValue* value = args != nullptr && fl_value_get_type(args) == FL_VALUE_TYPE_MAP
                       ? fl_value_lookup_string(args, key)
                       : nullptr;
  return value != nullptr && fl_value_get_type(value) == FL_VALUE_TYPE_BOOL &&
         fl_value_get_bool(value);
}

void Respond(FlMethodCall* call, FlMethodResponse* response) {
  fl_method_call_respond(call, response, nullptr);
  g_object_unref(response);
}

void HandleMethod(FlMethodChannel*, FlMethodCall* call, gpointer) {
  const gchar* method = fl_method_call_get_name(call);
  FlValue* args = fl_method_call_get_args(call);

  if (strcmp(method, "create") == 0) {
    if (g_surface == nullptr) g_surface = CreateSurface();
    if (g_surface == nullptr) {
      Respond(call, FL_METHOD_RESPONSE(fl_method_error_response_new(
                        "unavailable", "No Wayland subsurface support", nullptr)));
      return;
    }
    SetUnderlay(true);
    // Opaque to Dart; Windows hands back an HWND here.
    g_autoptr(FlValue) handle = fl_value_new_int(1);
    Respond(call, FL_METHOD_RESPONSE(fl_method_success_response_new(handle)));
    return;
  }

  if (g_surface == nullptr) {
    // Matches Windows: calls on a window that is gone are no-ops.
    if (strcmp(method, "attach") == 0) {
      RespondBool(call, false);
    } else {
      Respond(call, FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr)));
    }
    return;
  }
  VideoSurface* s = g_surface;

  if (strcmp(method, "setGeometry") == 0) {
    SetGeometry(s, ArgInt(args, "x"), ArgInt(args, "y"), ArgInt(args, "width"),
                ArgInt(args, "height"));
    Respond(call, FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr)));
  } else if (strcmp(method, "setVisible") == 0) {
    {
      std::lock_guard<std::mutex> lock(s->mutex);
      s->visible = ArgBool(args, "visible");
      g_message("HDR video: visible %d", s->visible);
      s->redraw = true;
      s->wake.notify_one();
    }
    Respond(call, FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr)));
  } else if (strcmp(method, "attach") == 0) {
    // Answered from the render thread once mpv's render context exists.
    auto* mpv = reinterpret_cast<mpv_handle*>(ArgInt(args, "mpv"));
    if (s->rendering || s->pending_attach != nullptr) {
      // The context serves one core; another player has to wait for it.
      RespondBool(call, s->rendering && s->pending_attach == nullptr &&
                            mpv == s->mpv);
      return;
    }
    s->mpv = mpv;
    if (s->mpv == nullptr) {
      RespondBool(call, false);
      return;
    }
    s->pending_attach = FL_METHOD_CALL(g_object_ref(call));
    s->quit = false;
    s->rendering = true;
    s->thread = std::thread(RenderThread, s);
  } else if (strcmp(method, "retarget") == 0) {
    {
      std::lock_guard<std::mutex> lock(s->mutex);
      s->retarget = true;
      s->redraw = true;
      s->wake.notify_one();
    }
    Respond(call, FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr)));
  } else if (strcmp(method, "detach") == 0) {
    // Answered once the render context is freed. mpv's video output must
    // already be off it, or freeing waits on the core. A core the context
    // does not serve has nothing to free here, and must not stop the one it
    // does.
    auto* mpv = reinterpret_cast<mpv_handle*>(ArgInt(args, "mpv"));
    if (!s->rendering || (mpv != nullptr && mpv != s->mpv)) {
      RespondBool(call, true);
      return;
    }
    if (s->pending_detach != nullptr) {
      Respond(call, FL_METHOD_RESPONSE(fl_method_error_response_new(
                        "busy", "Detach already in progress", nullptr)));
      return;
    }
    s->pending_detach = FL_METHOD_CALL(g_object_ref(call));
    s->detach_timeout = g_timeout_add(2000, OnDetachTimeout, s);
    StopRendering(s);
  } else if (strcmp(method, "destroy") == 0) {
    // The surface is shared: a player whose core it is not rendering leaves
    // it to the one it is.
    auto* mpv = reinterpret_cast<mpv_handle*>(ArgInt(args, "mpv"));
    if (s->rendering && mpv != nullptr && mpv != s->mpv) {
      RespondBool(call, true);
      return;
    }
    g_surface = nullptr;
    SetUnderlay(false);
    RespondBool(call, DestroySurface(s));
  } else {
    Respond(call, FL_METHOD_RESPONSE(fl_method_not_implemented_response_new()));
  }
}

}  // namespace

void moonfin_hdr_video_prepare_window(GtkWindow* window) {
  GdkScreen* screen = gtk_window_get_screen(window);
  GdkVisual* visual = gdk_screen_get_rgba_visual(screen);
  if (visual != nullptr) gtk_widget_set_visual(GTK_WIDGET(window), visual);

  g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
  g_autofree gchar* rule =
      g_strdup_printf("window.%s { background: none; }", kUnderlayClass);
  gtk_css_provider_load_from_data(css, rule, -1, nullptr);
  gtk_style_context_add_provider(gtk_widget_get_style_context(GTK_WIDGET(window)),
                                 GTK_STYLE_PROVIDER(css),
                                 GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

void moonfin_hdr_video_register(FlView* view, GtkWindow* window) {
  g_view = view;
  g_window = window;
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  g_channel = fl_method_channel_new(
      fl_engine_get_binary_messenger(fl_view_get_engine(view)),
      "moonfin/hdr_video", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(g_channel, HandleMethod, nullptr,
                                            nullptr);
}
