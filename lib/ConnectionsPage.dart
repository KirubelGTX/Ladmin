// ConnectionsPage.dart — UI only: box shows mode (NAPPING/LAN/USB/WAN), button
// opens picker to SWITCH modes. LOCAL asks the daemon for interfaces (IFACES)
// and sends the picked name, the daemon finds the MACs itself.
import 'dart:async';
import 'package:flutter/material.dart';
import 'layer2_bridge.dart';

class ConnectionsPage extends StatefulWidget {
  const ConnectionsPage({super.key});
  @override
  State<ConnectionsPage> createState() => _ConnectionsPageState();
}

class _ConnectionsPageState extends State<ConnectionsPage> {
  final _bridge = Layer2Bridge();
  String connMode = "...";
  bool switching = false;
  StreamSubscription<String>? _sub;

  // function:initState — listens to daemon replies and asks current mode. calls: _onLog, sendCommand.
  @override
  void initState() {
    super.initState();
    _sub = _bridge.logStream.listen(_onLog);
    _bridge.sendCommand("STATUS");
  }

  // function:_onLog — strips "📋 command: " prefix and matches STATUS/IFACES/SWITCHR replies. calls: setState, _openLocalPicker.
  void _onLog(String msg) {
    final t = msg.replaceFirst(RegExp(r'^📋 command: '), '').trim();
    if (t == "NAPPING" || t == "LAN" || t == "USB" || t == "WAN") {
      setState(() => connMode = t);
    } else if (t.startsWith("IFACES:")) {
      _openLocalPicker(t.substring(7).split(',').where((n) => n.isNotEmpty).toList());
    } else if (t == "SWITCHR WAN") {
      setState(() { connMode = "WAN"; switching = false; });
    } else if (t == "SWITCHR USB") {
      setState(() { connMode = "USB"; switching = false; });
    } else if (t == "SWITCHR LOCAL") {
      setState(() { connMode = "LAN"; switching = false; });
    } else if (t == "SWITCHR FAIL") {
      setState(() => switching = false);
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(content: Text("SWITCHR failed")));
    }
  }

  // function:_openSwitchSheet — shows mode options based on connMode. calls: _bridge.sendCommand.
  void _openSwitchSheet() {
    final options = connMode == "NAPPING"
        ? ["WAN", "USB", "LOCAL"]
        : ["WAN", "USB", "LOCAL"].where((m) => m != connMode).toList();

    showModalBottomSheet(
      context: context,
      builder: (ctx) => Column(
        mainAxisSize: MainAxisSize.min,
        children: options.map((opt) => ListTile(
          title: Text(opt),
          onTap: () async {
            Navigator.pop(ctx);
            if (opt == "WAN" || opt == "USB") {
              setState(() => switching = true);
              _bridge.sendCommand("SWITCH $opt");
            } else if (opt == "LOCAL") {
              _bridge.sendCommand("IFACES");
            }
          },
        )).toList(),
      ),
    );
  }

  // function:_openLocalPicker — shows daemon's interfaces, on pick sends SWITCH LOCAL. calls: _bridge.sendCommand.
  void _openLocalPicker(List<String> ifaces) {
    showModalBottomSheet(
      context: context,
      builder: (ctx) => Column(
        mainAxisSize: MainAxisSize.min,
        children: ifaces.isEmpty
            ? [const ListTile(title: Text("No interfaces found"))]
            : ifaces.map((name) => ListTile(
                title: Text(name),
                onTap: () {
                  Navigator.pop(ctx);
                  setState(() => switching = true);
                  _bridge.sendCommand('SWITCH LOCAL "$name"');
                },
              )).toList(),
      ),
    );
  }

  // function:dispose — stops listening to daemon replies. calls: cancel.
  @override
  void dispose() {
    _sub?.cancel();
    super.dispose();
  }

  // function:build — draws mode box, switch button and spinner. calls: _openSwitchSheet.
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text("Connections")),
      body: Stack(
        children: [
          Padding(
            padding: const EdgeInsets.all(16),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                Card(
                  child: Padding(
                    padding: const EdgeInsets.all(16),
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: [
                        const Text("Connection", style: TextStyle(fontWeight: FontWeight.bold)),
                        const SizedBox(height: 6),
                        Text(connMode),
                      ],
                    ),
                  ),
                ),
                const SizedBox(height: 12),
                ElevatedButton(onPressed: _openSwitchSheet, child: const Text("Switch Mode")),
              ],
            ),
          ),
          if (switching)
            Container(
              color: Colors.black38,
              child: const Center(child: CircularProgressIndicator()),
            ),
        ],
      ),
    );
  }
}