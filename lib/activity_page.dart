// Flutter UI page for the wadmin PC-side Activity tab. Displays WiFi
// radio status, a scrollable message log, and a text input to send raw
// Layer-2 packets over the WiFi sniffer interface to the Android device.
// lib/activity_page.dart
import 'package:flutter/material.dart';
import 'dart:async';
import 'layer2_bridge.dart';
// protocol.dart removed — C++ handles protocol now 🧠

// class:ActivityPage — StatefulWidget for the PC Activity screen that receives the shared message list from MainScreen.
class ActivityPage extends StatefulWidget {
  final List<String> messages;
  const ActivityPage({super.key, required this.messages});

  @override
  State<ActivityPage> createState() => _ActivityPageState();
}

// class:_ActivityPageState — manages WiFi status indicator, packet subscription, and Layer-2 packet sending via Layer2Bridge.
class _ActivityPageState extends State<ActivityPage> {
  final TextEditingController _sendController = TextEditingController();
  StreamSubscription<String>? _logSub;
  StreamSubscription<String>? _reloadSub;
  String _daemonSendMode = 'MS';
  Color _reloadColor = const Color(0xFF4CAF50); // green by default 🟢
  // function:initState — queries current WiFi status and subscribes to WiFi and packet event streams for live updates. calls: Layer2Bridge().getWifiStatus, Layer2Bridge().getWifiConnected, Layer2Bridge().packetStream.listen, Layer2Bridge().wifiStream.listen.
  @override
  void initState() {
    super.initState();
    // load existing logs from C++ buffer on open 📖
    final existing = Layer2Bridge().getAllLogs();
    if (existing.isNotEmpty) {
      widget.messages.addAll(existing);
    }
    // subscribe to C++ push_log live stream 🔥
_logSub = Layer2Bridge().logStream.listen((msg) {
      if (!mounted) return;
      setState(() {
        final matchReg = RegExp(r'INSTANT MATCH! Phone: ([0-9A-Fa-f:]+) \| RSSI:');
        final newMatch = matchReg.firstMatch(msg);
        if (newMatch != null &&
            widget.messages.isNotEmpty &&
            matchReg.firstMatch(widget.messages.last)?.group(1) == newMatch.group(1)) {
          // same phone as last MATCH line — just replace the whole line (updates RSSI) 🔄
          widget.messages[widget.messages.length - 1] = msg;
        } else {
          widget.messages.add(msg);
          if (widget.messages.length > 200) widget.messages.removeAt(0);
        }
      });
    });
    // subscribe to reload result stream — flips button red for 5s on fail only 🔄
    _reloadSub = Layer2Bridge().reloadStream.listen((msg) {
      if (!mounted) return;
      if (msg == 'RELOAD_FAIL') {
        setState(() => _reloadColor = const Color(0xFFDD4646)); // red 🔴
        Future.delayed(const Duration(seconds: 5), () {
          if (!mounted) return;
          setState(() => _reloadColor = const Color(0xFF4CAF50)); // back to green 🟢
        });
      }
    });
  }

  // function:dispose — cancels packet subscription and disposes the text controller. calls: _packetSub.cancel, _sendController.dispose, super.dispose.
  @override
  void dispose() {
    _logSub?.cancel();
    _reloadSub?.cancel();
    _sendController.dispose();
    super.dispose();
  }

  // function:_buildModePill — small standalone CM/MS toggle pill, no button
  // wrapper around it (unlike Android's version). tap either side to switch
  // _daemonSendMode.
  Widget _buildModePill() {
    final bool isCm = _daemonSendMode == 'CM';
    return Container(
      height: 36,
      width: 64,
      padding: const EdgeInsets.all(3),
      decoration: BoxDecoration(
        color: Colors.black45,
        borderRadius: BorderRadius.circular(18),
        border: Border.all(color: const Color(0xFF3A3A3A)),
      ),
      child: Stack(
        children: [
          AnimatedAlign(
            duration: const Duration(milliseconds: 200),
            curve: Curves.easeOut,
            alignment: isCm ? Alignment.centerLeft : Alignment.centerRight,
            child: FractionallySizedBox(
              widthFactor: 0.5,
              child: Container(
                decoration: BoxDecoration(
                  color: const Color(0xFFDD4646),
                  borderRadius: BorderRadius.circular(15),
                ),
              ),
            ),
          ),
          Row(
            children: [
              Expanded(
                child: GestureDetector(
                  onTap: () => setState(() => _daemonSendMode = 'CM'),
                  child: Center(
                    child: Text('CM',
                      style: TextStyle(
                        fontSize: 10, fontWeight: FontWeight.bold,
                        color: isCm ? Colors.white : Colors.white70,
                      )),
                  ),
                ),
              ),
              Expanded(
                child: GestureDetector(
                  onTap: () => setState(() => _daemonSendMode = 'MS'),
                  child: Center(
                    child: Text('MS',
                      style: TextStyle(
                        fontSize: 10, fontWeight: FontWeight.bold,
                        color: !isCm ? Colors.white : Colors.white70,
                      )),
                  ),
                ),
              ),
            ],
          ),
        ],
      ),
    );
  }

  // function:_sendMessage — sends the trimmed input text as a raw Layer-2 packet via Layer2Bridge and appends it to the message log. calls: Layer2Bridge().send.
  void _sendMessage() {
    final text = _sendController.text.trim();
    if (text.isEmpty) return;
    final ok = _daemonSendMode == 'CM'
        ? Layer2Bridge().sendCommand(text)
        : Layer2Bridge().send(text);
    if (!ok && mounted) {
      ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(
          content: Text('Send failed ❌ — packet not delivered'),
          backgroundColor: Color(0xFFDD4646),
          duration: Duration(seconds: 2),
        ),
      );
    }
    if (mounted) {
      setState(() {
        widget.messages.add('SENT: $text');
        if (widget.messages.length > 200) widget.messages.removeAt(0);
      });
    }
    _sendController.clear();
  }

 

  // function:build — renders the Activity page with WiFi status row, scrollable message log, and message input bar. calls: _sendMessage, _statusButton, Navigator.pop.
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: const Color(0xFF0A0A0A),
      appBar: AppBar(
        backgroundColor: const Color(0xFF1A1A1A),
        title: const Text('Activity Log', style: TextStyle(color: Colors.white)),
        leading: IconButton(
          icon: const Icon(Icons.arrow_back, color: Colors.grey),
          onPressed: () => Navigator.pop(context),
        ),
        actions: [
          // function:_reload — triggers C++ scan/pick/construct/connect flow; button flips red for 5s only on fail. calls: Layer2Bridge().reloadAndConnect.
          IconButton(
            icon: Icon(Icons.refresh, color: _reloadColor),
            tooltip: 'Reload',
            onPressed: () {
              Layer2Bridge().reloadAndConnect();
            },
          ),
          // function:_clearLogs — wipes on-screen log AND the C++ ring buffer. calls: setState, Layer2Bridge().clearLogs.
          IconButton(
            icon: const Icon(Icons.delete_sweep, color: Colors.grey),
            tooltip: 'Clear',
            onPressed: () {
              setState(() {
                widget.messages.clear();
              });
              Layer2Bridge().clearLogs();
            },
          ),
          // function:_fireHardCheck — kills all daemons, re-syncs the auto file to device MAC, and redeploys. calls: Layer2Bridge().hardCheck.
          IconButton(
            icon: const Icon(Icons.local_fire_department, color: Color(0xFFDD4646)),
            tooltip: 'Fire',
            onPressed: () {
              Layer2Bridge().killLocalBlaster();
            },
          ),

        ],
      ),
      body: Column(
        children: [

          Expanded(
            child: widget.messages.isEmpty
                ? const Center(
                    child: Text('No messages yet…',
                        style: TextStyle(color: Colors.grey, fontSize: 11)),
                  )
                : ListView.builder(
                    padding: const EdgeInsets.all(6),
                    itemCount: widget.messages.length,
                    itemBuilder: (_, i) => Text(
                      widget.messages[i],
                      style: const TextStyle(
                        color: Colors.white70,
                        fontFamily: 'monospace',
                        fontSize: 10,
                      ),
                    ),
                  ),
          ),
          Container(
            color: const Color(0xFF1A1A1A),
            padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 6),
            child: Row(
              children: [
                _buildModePill(),
                const SizedBox(width: 8),
                Expanded(
                  child: SizedBox(
                    height: 36,
                    child: TextField(
                      controller: _sendController,
                      style: const TextStyle(fontSize: 12, color: Colors.white),
                      decoration: InputDecoration(
                        hintText: 'Type a message…',
                        hintStyle: TextStyle(color: Colors.grey[600], fontSize: 11),
                        contentPadding: const EdgeInsets.symmetric(horizontal: 8),
                        border: OutlineInputBorder(
                          borderRadius: BorderRadius.circular(4),
                          borderSide: const BorderSide(color: Color(0xFF3A3A3A)),
                        ),
                        enabledBorder: OutlineInputBorder(
                          borderRadius: BorderRadius.circular(4),
                          borderSide: const BorderSide(color: Color(0xFF3A3A3A)),
                        ),
                        focusedBorder: OutlineInputBorder(
                          borderRadius: BorderRadius.circular(4),
                          borderSide: const BorderSide(color: Color(0xFFDD4646)),
                        ),
                      ),
                      onSubmitted: (_) => _sendMessage(),
                    ),
                  ),
                ),
                const SizedBox(width: 8),
                ElevatedButton(
                  onPressed: _sendMessage,
                  style: ElevatedButton.styleFrom(
                    backgroundColor: const Color(0xFFDD4646),
                    padding: const EdgeInsets.symmetric(horizontal: 12),
                    minimumSize: const Size(0, 36),
                  ),
                  child: const Text('Send', style: TextStyle(fontSize: 11)),
                ),
              ],
            ),
          ),
        ],
      ),
    );
  }
}