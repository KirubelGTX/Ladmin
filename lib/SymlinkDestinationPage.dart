// lib/SymlinkDestinationPage.dart
// Small folder-only browser used to pick where a new symlink should be
// created. Takes the target path (the file/folder being linked) as input.
// Shows only folders (no files), with an up-arrow and a "Create Here"
// button that creates the symlink in the currently browsed folder.

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

// SymlinkDestinationPage — stateful page for picking a destination folder, calls _loadDirectory and _createHere
class SymlinkDestinationPage extends StatefulWidget {
  final String targetPath;
  const SymlinkDestinationPage({super.key, required this.targetPath});

  @override
  State<SymlinkDestinationPage> createState() => _SymlinkDestinationPageState();
}

class _SymlinkDestinationPageState extends State<SymlinkDestinationPage> {
  static const _channel = MethodChannel('com.ladmin/filebrowser');
  String _currentPath = '/';
  List<String> _folders = [];

  // initState — loads the initial folder listing, calls _loadDirectory
  @override
  void initState() {
    super.initState();
    _loadDirectory();
  }

  // _loadDirectory — calls the native channel for _currentPath and keeps only folder entries in _folders
  Future<void> _loadDirectory() async {
    final result = await _channel.invokeMethod<List<Object?>>(
      'listDirectory',
      {'path': _currentPath, 'show_hidden': false},
    );
    final entries = (result ?? []).map((e) => Map<String, dynamic>.from(e as Map)).toList();
    setState(() {
      _folders = entries
          .where((e) => e['is_folder'] as bool)
          .map((e) => e['name'] as String)
          .toList();
    });
  }

  // _goToParent — moves _currentPath up one level and reloads, calls _loadDirectory
  void _goToParent() {
    if (_currentPath == '/') return;
    final parts = _currentPath.split('/')..removeWhere((p) => p.isEmpty);
    parts.removeLast();
    _currentPath = parts.isEmpty ? '/' : '/${parts.join('/')}';
    _loadDirectory();
  }

  // _openFolder — appends the folder name to _currentPath and reloads, calls _loadDirectory
  void _openFolder(String name) {
    _currentPath = _currentPath == '/' ? '/$name' : '$_currentPath/$name';
    _loadDirectory();
  }

  // _createHere — calls the native channel to create the symlink in _currentPath, then closes this page
  Future<void> _createHere() async {
    await _channel.invokeMethod('createSymlinkAt', {
      'target_path': widget.targetPath,
      'containing_folder': _currentPath,
    });
    if (mounted) Navigator.of(context).pop();
  }

  // build — returns Scaffold with path bar, folder list, and a "Create Here" button
  @override
  Widget build(BuildContext context) {
    return ClipRRect(
      borderRadius: BorderRadius.circular(12),
      child: Scaffold(
        backgroundColor: const Color(0xFF1E1E1E),
        body: SafeArea(
          child: Column(
            children: [
              Row(
                children: [
                  IconButton(
                    icon: const Icon(Icons.arrow_back, color: Colors.white),
                    onPressed: () => Navigator.of(context).pop(),
                  ),
                  IconButton(
                    icon: const Icon(Icons.arrow_upward, color: Colors.white),
                    onPressed: _goToParent,
                  ),
                  Expanded(
                    child: Text(_currentPath, style: const TextStyle(color: Colors.white)),
                  ),
                  ElevatedButton(
                    onPressed: _createHere,
                    child: const Text('Create Here'),
                  ),
                  const SizedBox(width: 12),
                ],
              ),
              Expanded(
                child: ListView.builder(
                  itemCount: _folders.length,
                  itemBuilder: (context, index) {
                    final name = _folders[index];
                    return ListTile(
                      leading: const Icon(Icons.folder, color: Colors.white70),
                      title: Text(name, style: const TextStyle(color: Colors.white)),
                      onTap: () => _openFolder(name),
                    );
                  },
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }
}