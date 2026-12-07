import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';

import 'hdr_composition.dart';

/// Dart side of `windows/runner/hdr_video_window.cpp` and
/// `linux/runner/hdr_video_window.cc`: the window mpv renders HDR video into.
///
/// On Windows the runner owns nothing but the window's lifetime and geometry.
/// mpv creates and owns the D3D11 swapchain once it is handed the HWND as
/// `wid`, which is what gives `target-colorspace-hint` a swapchain to tag -
/// the shared texture path has none.
///
/// Wayland has no `wid`, so on Linux the runner renders too: [attach] hands it
/// the mpv core, and it draws through mpv's render API into a subsurface it
/// tags for the output itself, reporting the result in [outputHdr].
class HdrVideoWindow {
  HdrVideoWindow() {
    _channel.setMethodCallHandler((call) async {
      switch (call.method) {
        case 'monitorChanged':
          onMonitorChanged?.call();
        case 'outputChanged':
          final args = call.arguments as Map<Object?, Object?>?;
          outputHdr.value = args?['hdr'] == true;
      }
    });
  }

  static const MethodChannel _channel = MethodChannel('moonfin/hdr_video');

  /// Linux only: whether the runner is presenting HDR, as it settled against
  /// the compositor's preferred description. Null while nothing is attached.
  final ValueNotifier<bool?> outputHdr = ValueNotifier<bool?>(null);

  /// Fired by the runner when the window crosses onto another monitor.
  ///
  /// mpv negotiates its swapchain colorspace once, at creation, against the
  /// display it is created on - so a window dragged from an SDR screen to an
  /// HDR one keeps outputting SDR until the renderer is recreated. The
  /// backend hooks this to cycle the renderer.
  void Function()? onMonitorChanged;

  int? _handle;
  Rect? _geometry;
  bool _visible = false;
  bool _unavailable = false;

  /// The HWND, once created. Null until [create] succeeds.
  int? get handle => _handle;

  /// Creates the window and returns its HWND, or null if it could not be
  /// created. Safe to call repeatedly; the second call returns the same
  /// handle.
  Future<int?> create() async {
    if (_handle != null) return _handle;
    if (_unavailable) return null;
    try {
      // The arrangement rides along; MOONFIN_HDR_DWM is parsed once, in
      // hdr_composition_io.dart.
      final handle = await _channel.invokeMethod<int>('create', {
        'dwmMode': HdrComposition.dwmMode,
      });
      if (handle == null || handle == 0) return null;
      _handle = handle;
      return handle;
    } on MissingPluginException {
      // Not a Windows build, or the runner predates the channel.
      _unavailable = true;
      return null;
    } on PlatformException {
      return null;
    }
  }

  /// Moves the window to [rect], in physical pixels relative to the top-level
  /// window's client area.
  Future<void> setGeometry(Rect rect) async {
    if (_handle == null) return;
    if (_geometry == rect) return;
    _geometry = rect;
    try {
      await _channel.invokeMethod<void>('setGeometry', {
        'x': rect.left.round(),
        'y': rect.top.round(),
        'width': rect.width.round(),
        'height': rect.height.round(),
      });
    } on PlatformException {
      // Geometry is pushed again on the next layout, so a dropped update
      // corrects itself.
    }
  }

  Future<void> setVisible(bool visible) async {
    if (_handle == null || _visible == visible) return;
    _visible = visible;
    try {
      await _channel.invokeMethod<void>('setVisible', {'visible': visible});
    } on PlatformException {
      _visible = !visible;
    }
  }

  /// Whoever is currently presenting the video, so a departing presenter
  /// cannot hide a window its successor has already claimed.
  ///
  /// The player screen is rebuilt on route changes, and the incoming state
  /// mounts before the outgoing one disposes - so a plain `setVisible(false)`
  /// in `dispose` lands last and wins, leaving mpv rendering into a window
  /// nobody can see. Claiming by identity makes the ordering irrelevant.
  ///
  /// A notifier because the app's backdrop has to clear while the full player
  /// holds the window, or it covers the video behind it.
  final ValueNotifier<Object?> claimedBy = ValueNotifier<Object?>(null);

  Future<void> claim(Object presenter, Rect rect) async {
    claimedBy.value = presenter;
    await setGeometry(rect);
    await setVisible(true);
  }

  /// Gives the window to [to] where it stands, so the departing presenter's
  /// release no longer hides it. The window keeps its place until the new
  /// owner claims a rect.
  void transferOwnership({required Object from, required Object to}) {
    if (identical(claimedBy.value, from)) claimedBy.value = to;
  }

  Future<void> release(Object presenter) async {
    if (!identical(claimedBy.value, presenter)) return;
    claimedBy.value = null;
    await setVisible(false);
  }

  /// Linux only: starts rendering the mpv core at [mpvHandle] into the
  /// surface. media_kit's render context for that core must be gone first -
  /// mpv allows one - and mpv's `vo` reinitialised afterwards to pick this one
  /// up. Returns whether the render context was created.
  Future<bool> attach(int mpvHandle) async {
    if (_handle == null) return false;
    _mpv = mpvHandle;
    try {
      return await _channel.invokeMethod<bool>('attach', {
            'mpv': mpvHandle,
          }) ??
          false;
    } on PlatformException {
      return false;
    }
  }

  /// Linux only: stops rendering and frees the render context. mpv's `vo`
  /// must be off it first, or freeing waits on the core. False when the
  /// render thread would not stop and still holds the render context.
  Future<bool> detach() async {
    if (_handle == null) return true;
    var stopped = true;
    try {
      stopped =
          await _channel.invokeMethod<bool>('detach', {'mpv': _mpv}) ?? true;
    } on PlatformException {
      // Destroying the window stops the render thread as well.
    }
    if (!stopped) renderThreadStuck = true;
    outputHdr.value = null;
    return stopped;
  }

  /// Linux only: has the runner set mpv's target-* options again, after a
  /// custom mpv.conf was applied over the ones it set for the surface.
  Future<void> retarget() async {
    if (_handle == null || _mpv == null) return;
    try {
      await _channel.invokeMethod<void>('retarget');
    } on PlatformException {
      // Nothing is attached any more.
    }
  }

  /// The mpv core last attached, so a runner shared between players acts only
  /// for the one it renders.
  int? _mpv;

  /// Linux only: a render thread was left running on the core, so the core
  /// must never be freed. Outlives the window handle on purpose.
  bool renderThreadStuck = false;

  /// False on Linux when the render thread would not stop: it still uses the
  /// mpv core, which must then be left alive.
  Future<bool> destroy() async {
    if (_handle == null) return true;
    _handle = null;
    _geometry = null;
    _visible = false;
    outputHdr.value = null;
    final mpv = _mpv;
    _mpv = null;
    var stopped = true;
    try {
      stopped = await _channel.invokeMethod<bool>(
            'destroy',
            mpv == null ? null : {'mpv': mpv},
          ) ??
          true;
    } on PlatformException {
      // The window goes with the runner either way.
    }
    if (!stopped) renderThreadStuck = true;
    return stopped;
  }
}
