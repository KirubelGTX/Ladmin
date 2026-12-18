// lib/ActiveWindow.dart
// Active Window page — shows the phone's currently active app package
// name, live. Listens to Layer2Bridge().activeWindowStream and updates
// on every cm:AC packet from Android. Dart UI only, no logic here.
// class:ActiveWindowPage — stateful page showing the live phone active window value.
// class:_ActiveWindowPageState — holds the current value, subscribes to activeWindowStream.
import 'package:flutter/material.dart';
import 'dart:async';
import 'dart:typed_data';
import 'dart:ui' as ui;
import 'layer2_bridge.dart';

class ActiveWindowPage extends StatefulWidget {
  const ActiveWindowPage({super.key});

  @override
  State<ActiveWindowPage> createState() => _ActiveWindowPageState();
}

class _ActiveWindowPageState extends State<ActiveWindowPage> {
  late String _activeWindow;
  Uint8List? _iconBytes;
  ui.Image? _iconImage;
  StreamSubscription<String>? _sub;
  StreamSubscription<Uint8List?>? _iconSub;

  // function:initState — subscribes to activeWindowStream for live updates. calls: Layer2Bridge().activeWindowStream.listen.
  @override
  void initState() {
    super.initState();
    _activeWindow = Layer2Bridge().getPhoneActiveWindow();
    _sub = Layer2Bridge().activeWindowStream.listen((value) {
      setState(() => _activeWindow = value);
    });
    _iconSub = Layer2Bridge().activeWindowIconStream.listen((bytes) async {
      if (bytes == null) {
        if (mounted) setState(() => _iconImage = null);
        return;
      }
      // decode raw RGBA 96x96 bytes into a ui.Image for RawImage widget 🖼️
      try {
        final completer = ui.ImmutableBuffer.fromUint8List(bytes);
        final buffer = await completer;
        final descriptor = await ui.ImageDescriptor.raw(
          buffer,
          width: 96,
          height: 96,
          pixelFormat: ui.PixelFormat.rgba8888,
        );
        final codec = await descriptor.instantiateCodec();
        final frame = await codec.getNextFrame();
        if (mounted) setState(() => _iconImage = frame.image);
      } catch (e) {
        // ignore decode errors
      }
    });
  }

  // function:dispose — cancels the activeWindowStream subscription. calls: _sub.cancel.
  @override
  void dispose() {
    _sub?.cancel();
    _iconSub?.cancel();
    super.dispose();
  }

  // function:_formatActiveWindow — splits "appName:pkg" into "appName (pkg)" for display, falls back to raw value if no colon found. calls: nothing.
  String _formatActiveWindow(String raw) {
    final colonPos = raw.indexOf(':');
    if (colonPos == -1) return raw;
    final appName = raw.substring(0, colonPos);
    final pkg = raw.substring(colonPos + 1);
    return "$appName ($pkg)";
  }

  // function:build — renders the page with a back button and the live active window value. calls: nothing.
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: const Color(0xFF0A0A0A),
      body: SafeArea(
        child: Padding(
          padding: const EdgeInsets.all(20),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              IconButton(
                icon: const Icon(Icons.arrow_back, color: Colors.white),
                onPressed: () => Navigator.pop(context),
              ),
              const SizedBox(height: 20),
              const Text('Active Window', style: TextStyle(fontSize: 22, fontWeight: FontWeight.bold, color: Colors.white)),
              const SizedBox(height: 24),
              Container(
                width: double.infinity,
                padding: const EdgeInsets.all(20),
                decoration: BoxDecoration(
                  color: const Color(0xFF1A1A1A),
                  borderRadius: BorderRadius.circular(12),
                  border: Border.all(color: const Color(0xFF3A3A3A)),
                ),
                child: Row(
                  children: [
                    Padding(
                      padding: const EdgeInsets.only(right: 12),
                      child: _iconImage != null
                          ? RawImage(
                              image: _iconImage,
                              width: 48,
                              height: 48,
                            )
                          : const Icon(Icons.apps, color: Colors.white54, size: 48),
                    ),
                    Expanded(
                      child: Text(
                        _formatActiveWindow(_activeWindow),
                        style: const TextStyle(fontSize: 16, color: Colors.cyanAccent, fontFamily: 'monospace'),
                      ),
                    ),
                  ],
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }
}