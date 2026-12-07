#ifndef RUNNER_HDR_VIDEO_WINDOW_H_
#define RUNNER_HDR_VIDEO_WINDOW_H_

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

// The surface mpv renders video into on Wayland, and the Linux side of the
// `moonfin/hdr_video` channel (lib/playback/hdr_video_window.dart).
//
// media_kit renders into an 8-bit texture that Flutter composites, so every
// HDR stream reaches the screen as SDR. mpv cannot embed itself in another
// client's window on Wayland the way `wid` does on Windows, so the runner owns
// the surface instead: a wl_subsurface below the window's own surface, drawn
// by mpv's render API on a 10-bit EGL context of its own. The Flutter view
// clears to transparent while it is up, so the video shows wherever Flutter
// paints nothing, and controls draw over it natively.
//
// When the compositor's preferred description for the window is HDR, the
// surface is tagged PQ/BT.2020 with that peak as its mastering luminance and
// mpv tone maps to the same peak, so the compositor passes it through.

// Registers the channel. |window| must already have the RGBA visual set up by
// moonfin_hdr_video_prepare_window.
void moonfin_hdr_video_register(FlView* view, GtkWindow* window);

// Gives |window| an RGBA visual and the CSS that clears its background while
// the video is under it. Must run before the window is realized.
void moonfin_hdr_video_prepare_window(GtkWindow* window);

#endif  // RUNNER_HDR_VIDEO_WINDOW_H_
