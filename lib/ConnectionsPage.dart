// ConnectionsPage.dart — mirrors Android's connection page: box shows mode
// (NAPPING/LAN/USB/WAN), button opens picker to SWITCH modes. LOCAL mode
// lists PC's own interfaces via "ip link" instead of hotspot devices,
// always sends ff:ff:ff:ff:ff:ff as receiver mac.
import 'dart:async';
import 'dart:io';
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

  @override
  void initState() {
    super.initState();
    _sub = _bridge.logStream.listen(_onLog);
    _bridge.sendCommand("STATUS");
  }

  // function:_onLog — strips "📋 command: " prefix and matches STATUS/SWITCHR replies. calls: setState.
  void _onLog(String msg) {
    final t = msg.replaceFirst(RegExp(r'^📋 command: '), '').trim();
    if (t == "NAPPING" || t == "LAN" || t == "USB" || t == "WAN") {
      setState(() => connMode = t);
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

  // function:_getInterfaces — runs "ip link", parses interface names + macs. calls: Process.run.
  Future<List<MapEntry<String, String>>> _getInterfaces() async {
    final result = await Process.run('ip', ['link']);
    final lines = (result.stdout as String).split('\n');
    final List<MapEntry<String, String>> ifaces = [];
    String? currentName;
    for (final line in lines) {
      final nameMatch = RegExp(r'^\d+: ([^:@]+)[:@]').firstMatch(line);
      if (nameMatch != null) currentName = nameMatch.group(1);
      final macMatch = RegExp(r'link/ether ([0-9a-f:]{17})').firstMatch(line);
      if (macMatch != null && currentName != null) {
        ifaces.add(MapEntry(currentName, macMatch.group(1)!));
        currentName = null;
      }
    }
    return ifaces;
  }

  // function:_openSwitchSheet — shows mode options based on connMode. calls: _getInterfaces, _bridge.sendCommand.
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
              _openLocalPicker();
            }
          },
        )).toList(),
      ),
    );
  }

  // function:_openLocalPicker — lists PC interfaces, on pick sends SWITCH LOCAL. calls: _getInterfaces, _bridge.sendCommand.
  void _openLocalPicker() async {
    final ifaces = await _getInterfaces();
    if (!mounted) return;
    showModalBottomSheet(
      context: context,
      builder: (ctx) => Column(
        mainAxisSize: MainAxisSize.min,
        children: ifaces.isEmpty
            ? [const ListTile(title: Text("No interfaces found"))]
            : ifaces.map((e) => ListTile(
                title: Text(e.key),
                subtitle: Text(e.value),
                onTap: () {
                  Navigator.pop(ctx);
                  setState(() => switching = true);
                  _bridge.sendCommand('SWITCH LOCAL "${e.key}" ${e.value} ff:ff:ff:ff:ff:ff');
                },
              )).toList(),
      ),
    );
  }

  @override
  void dispose() {
    _sub?.cancel();
    super.dispose();
  }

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