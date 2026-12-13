// Flutter UI page for receiving files from Android over the fo: protocol.
// Shows incoming file transfer status — waiting, receiving chunks, done.
// Talks to C++ file_receiver.cpp via packetStream from Layer2Bridge.
import 'package:flutter/material.dart';
import 'layer2_bridge.dart';
import 'dart:async';

// class:FileReceiverPage — StatefulWidget for the PC file receive screen.
class FileReceiverPage extends StatefulWidget {
  const FileReceiverPage({super.key});
  @override State<FileReceiverPage> createState() => _FileReceiverPageState();
}

// class:_FileReceiverPageState — listens to packetStream for fo: events and updates status UI.
class _FileReceiverPageState extends State<FileReceiverPage> {
  StreamSubscription? _sub;
  String _status = '⏳ Waiting for Android to send a file...';
  String _dst = '';
  int _chunks = 0;

  // function:initState — subscribes to logStream and filters fo: events for UI updates. calls: Layer2Bridge().logStream.listen.
  @override
  void initState() {
    super.initState();
    _sub = Layer2Bridge().logStream.listen((pkt) {
      if (pkt.startsWith('fo:rq')) {
        final parts = pkt.split('|');
        final dst = parts.length > 3 ? parts[3] : '';
        setState(() { _dst = dst; _chunks = 0; _status = '📥 Receiving: $dst'; });
      } else if (pkt.startsWith('fo:dt')) {
        setState(() { _chunks++; _status = '📦 Got chunk #$_chunks → $_dst'; });
      } else if (pkt.startsWith('fo:fn')) {
        setState(() { _status = '✅ File saved → $_dst'; });
      }
    });
  }

  // function:dispose — cancels packetStream subscription on teardown. calls: _sub.cancel.
  @override
  void dispose() { _sub?.cancel(); super.dispose(); }

  // function:build — renders status card with icon and current transfer state. calls: nothing.
  @override
  Widget build(BuildContext context) => Scaffold(
    backgroundColor: const Color(0xFF0D0D0D),
    appBar: AppBar(
      backgroundColor: const Color(0xFF0D0D0D),
      title: const Text('File Receiver', style: TextStyle(fontWeight: FontWeight.bold)),
    ),
    body: Padding(
      padding: const EdgeInsets.all(24),
      child: Column(
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          const Icon(Icons.download_rounded, size: 72, color: Colors.orangeAccent),
          const SizedBox(height: 32),
          Container(
            width: double.infinity,
            padding: const EdgeInsets.all(20),
            decoration: BoxDecoration(
              color: const Color(0xFF1A1A1A),
              borderRadius: BorderRadius.circular(14),
              border: Border.all(color: Colors.orangeAccent.withOpacity(0.4)),
            ),
            child: Text(_status, style: const TextStyle(color: Colors.white70, fontSize: 15)),
          ),
        ],
      ),
    ),
  );
}