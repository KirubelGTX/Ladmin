// lib/NotificationPage.dart
// Notification page — shows the permanent notification history as separate
// cards, newest first. Pulls full history from C++ on open via
// getAllNotifications, then listens to notificationStream for live new ones.
// class:NotificationPage — stateful page showing all archived notifications as cards.
// class:_NotificationPageState — holds the notification list, subscribes to notificationStream.
import 'package:flutter/material.dart';
import 'dart:async';
import 'dart:io';
import 'layer2_bridge.dart';

class NotificationPage extends StatefulWidget {
  const NotificationPage({super.key});

  @override
  State<NotificationPage> createState() => _NotificationPageState();
}

class _NotificationPageState extends State<NotificationPage> {
  final List<Map<String, String>> _notifications = [];
  StreamSubscription<String>? _sub;
  // _filterPkg — currently selected package filter, null = show all 📦
  String? _filterPkg;
  // _filterBarVisible — whether the app-name filter bar is showing 🎛️
  bool _filterBarVisible = false;

  // function:_parseEntry — splits an "appName|pkg|content|timestamp|hasImage" string into a field map. calls: none.
  Map<String, String> _parseEntry(String raw) {
    final parts = raw.split('|');
    return {
      'appName': parts.isNotEmpty ? parts[0] : '',
      'pkg': parts.length > 1 ? parts[1] : '',
      'content': parts.length > 2 ? parts[2] : '',
      'timestamp': parts.length > 3 ? parts[3] : '',
      'hasImage': parts.length > 4 ? parts[4] : 'no',
    };
  }

  // function:initState — loads full history from C++ then subscribes to live new notifications. calls: Layer2Bridge().getAllNotifications, Layer2Bridge().notificationStream.listen.
  @override
  void initState() {
    super.initState();
    final history = Layer2Bridge().getAllNotifications();
    _notifications.addAll(history.map(_parseEntry));
    _sub = Layer2Bridge().notificationStream.listen((raw) {
      setState(() => _notifications.insert(0, _parseEntry(raw)));
    });
  }

  // function:dispose — cancels the notificationStream subscription. calls: _sub.cancel.
  @override
  void dispose() {
    _sub?.cancel();
    super.dispose();
  }

  // function:_appLabel — shortens a package name to a readable label, taking the last dot segment. calls: none.
  String _appLabel(String pkg) {
    final parts = pkg.split('.');
    if (parts.isEmpty) return pkg;
    final last = parts.last;
    return last.isEmpty ? pkg : last[0].toUpperCase() + last.substring(1);
  }

  // function:_uniqueApps — returns unique {appName, pkg} pairs from _notifications, dedup by
  // pkg, first-seen order preserved, skips entries with empty pkg. calls: none.
  List<Map<String, String>> _uniqueApps() {
    final seen = <String>{};
    final result = <Map<String, String>>[];
    for (final n in _notifications) {
      final pkg = n['pkg'] ?? '';
      if (pkg.isEmpty || seen.contains(pkg)) continue;
      seen.add(pkg);
      result.add({
        'appName': n['appName']?.isNotEmpty == true ? n['appName']! : _appLabel(pkg),
        'pkg': pkg,
      });
    }
    return result;
  }

  // function:_iconPathFor — builds the on-disk path of the icon.png for a notification entry
  // from its timestamp folder. returns null if the entry has no timestamp. calls: none.
  String? _iconPathFor(Map<String, String> n) {
    final ts = n['timestamp'];
    if (ts == null || ts.isEmpty) return null;
    return '/data/admin/NotificationHistory/$ts/icon.png';
  }

  // function:_notificationCard — builds one styled card for a single notification entry. calls: _appLabel, _iconPathFor.
  Widget _notificationCard(Map<String, String> n) {
    final hasImage = n['hasImage'] == 'yes';
    return Container(
      margin: const EdgeInsets.only(bottom: 12),
      padding: const EdgeInsets.all(16),
      decoration: BoxDecoration(
        color: const Color(0xFF1A1A1A),
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: const Color(0xFF3A3A3A)),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(
            children: [
              Builder(builder: (_) {
                final path = _iconPathFor(n);
                if (path == null) return const SizedBox(width: 28, height: 28);
                return ClipRRect(
                  borderRadius: BorderRadius.circular(6),
                  child: Image.file(
                    File(path),
                    width: 28,
                    height: 28,
                    fit: BoxFit.cover,
                    gaplessPlayback: true,
                    errorBuilder: (_, __, ___) => const SizedBox(
                      width: 28,
                      height: 28,
                      child: Icon(Icons.notifications, size: 20, color: Colors.white38),
                    ),
                  ),
                );
              }),
              const SizedBox(width: 10),
              Container(
                padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 4),
                decoration: BoxDecoration(
                  color: const Color(0xFF0EFF00).withOpacity(0.12),
                  borderRadius: BorderRadius.circular(8),
                ),
                child: Text(
                  n['appName']?.isNotEmpty == true ? n['appName']! : _appLabel(n['pkg'] ?? ''),
                  style: const TextStyle(color: Color(0xFF0EFF00), fontWeight: FontWeight.bold, fontSize: 12),
                ),
              ),
              const Spacer(),
              if (hasImage) const Icon(Icons.image, size: 16, color: Colors.cyanAccent),
              if (hasImage) const SizedBox(width: 6),
              Text(
                n['timestamp']?.replaceAll('_', ' ') ?? '',
                style: const TextStyle(color: Colors.white38, fontSize: 10, fontFamily: 'monospace'),
              ),
            ],
          ),
          const SizedBox(height: 10),
          Text(
            n['content'] ?? '',
            style: const TextStyle(color: Colors.white70, fontSize: 14),
          ),
        ],
      ),
    );
  }

  // function:_confirmClearAll — shows a confirm dialog, wipes everything on disk + Dart list on confirm. calls: Layer2Bridge().clearAllNotifications, setState.
  void _confirmClearAll() {
    showDialog(
      context: context,
      builder: (ctx) => AlertDialog(
        backgroundColor: const Color(0xFF1A1A1A),
        title: const Text('Clear All Notifications?', style: TextStyle(color: Colors.white)),
        content: const Text('This deletes every archived notification off disk permanently.', style: TextStyle(color: Colors.white70)),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('Cancel')),
          TextButton(
            onPressed: () {
              Layer2Bridge().clearAllNotifications();
              setState(() {
                _notifications.clear();
                _filterPkg = null;
                _filterBarVisible = false;
              });
              Navigator.pop(ctx);
            },
            child: const Text('Clear All', style: TextStyle(color: Color(0xFFDD4646))),
          ),
        ],
      ),
    );
  }

  // function:_buildFilterBar — horizontal scrollable chip row: "All" + one chip per unique
  // app. tapping sets _filterPkg. selected chip highlighted cyan. calls: _uniqueApps.
  Widget _buildFilterBar() {
    final apps = _uniqueApps();
    return Container(
      height: 40,
      margin: const EdgeInsets.only(bottom: 8),
      child: ListView(
        scrollDirection: Axis.horizontal,
        children: [
          Padding(
            padding: const EdgeInsets.only(right: 6),
            child: ChoiceChip(
              label: const Text('All'),
              selected: _filterPkg == null,
              onSelected: (_) => setState(() => _filterPkg = null),
              selectedColor: Colors.cyanAccent,
              labelStyle: TextStyle(
                color: _filterPkg == null ? Colors.black : Colors.white70,
                fontSize: 12,
                fontWeight: FontWeight.bold,
              ),
            ),
          ),
          ...apps.map((a) {
            final pkg = a['pkg']!;
            final selected = _filterPkg == pkg;
            return Padding(
              padding: const EdgeInsets.only(right: 6),
              child: ChoiceChip(
                label: Text(a['appName'] ?? pkg),
                selected: selected,
                onSelected: (_) => setState(() => _filterPkg = selected ? null : pkg),
                selectedColor: Colors.cyanAccent,
                labelStyle: TextStyle(
                  color: selected ? Colors.black : Colors.white70,
                  fontSize: 12,
                  fontWeight: FontWeight.bold,
                ),
              ),
            );
          }),
        ],
      ),
    );
  }

  // function:build — renders the page with a back button, clear-all button, and the scrollable list of notification cards. calls: _notificationCard.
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
              Row(
                children: [
                  IconButton(
                    icon: const Icon(Icons.arrow_back, color: Colors.white),
                    onPressed: () => Navigator.pop(context),
                  ),
                  const SizedBox(width: 8),
                  const Text('Notifications', style: TextStyle(fontSize: 22, fontWeight: FontWeight.bold, color: Colors.white)),
                  const Spacer(),
                  TextButton.icon(
                    onPressed: () => setState(() => _filterBarVisible = !_filterBarVisible),
                    icon: Icon(Icons.filter_list,
                        color: _filterBarVisible ? Colors.cyanAccent : Colors.white54, size: 18),
                    label: Text('Filter',
                        style: TextStyle(
                            color: _filterBarVisible ? Colors.cyanAccent : Colors.white54)),
                  ),
                  TextButton.icon(
                    onPressed: _confirmClearAll,
                    icon: const Icon(Icons.delete_sweep, color: Color(0xFFDD4646), size: 18),
                    label: const Text('Clear All', style: TextStyle(color: Color(0xFFDD4646))),
                  ),
                ],
              ),
              if (_filterBarVisible) _buildFilterBar(),
              const SizedBox(height: 20),
              Expanded(
                child: Builder(builder: (_) {
                  final visible = _filterPkg == null
                      ? _notifications
                      : _notifications.where((n) => n['pkg'] == _filterPkg).toList();
                  if (visible.isEmpty) {
                    return const Center(
                        child: Text('No notifications yet…', style: TextStyle(color: Colors.grey)));
                  }
                  return ListView.builder(
                    itemCount: visible.length,
                    itemBuilder: (_, i) => _notificationCard(visible[i]),
                  );
                }),
              ),
            ],
          ),
        ),
      ),
    );
  }
}