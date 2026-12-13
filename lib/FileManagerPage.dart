// lib/FileManagerPage.dart
// File Manager page — Chrome-style tabbed file browser starting at "/".
// Each tab holds its own path, entries, and hidden-file setting. Top bar
// shows tab buttons with close (X) and a + to add (Shift+click duplicates
// the active tab). Sidebar (Home/Downloads/Documents/Videos) and Ctrl+H
// hidden-toggle apply to whichever tab is active. Closing the last tab
// exits back to the main screen.

import 'dart:async';
import 'dart:io';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'SymlinkDestinationPage.dart';
import 'layer2_bridge.dart';
import 'TransferState.dart';

// _FileTab — holds one browsing session's state: current path, its listing, and hidden-file setting
class _FileTab {
  String path;
  List<Map<String, dynamic>> entries;
  bool showHidden;
  bool isEditingPath;
  bool isPhone;
  _FileTab({this.path = '/', List<Map<String, dynamic>>? entries, this.showHidden = false, this.isEditingPath = false, this.isPhone = false})
      : entries = entries ?? [];
}

// FileManagerPage — stateful page holding a list of tabs and which one is active, calls _loadDirectory
class FileManagerPage extends StatefulWidget {
  const FileManagerPage({super.key});

  @override
  State<FileManagerPage> createState() => _FileManagerPageState();
}

class _FileManagerPageState extends State<FileManagerPage> {
  static const _channel = MethodChannel('com.ladmin/filebrowser');
  final List<_FileTab> _tabs = [_FileTab()];
  int _activeIndex = 0;
  String _homeDir = '/root';
  final FocusNode _focusNode = FocusNode();
  final List<Map<String, String>> _selectedItems = [];
  bool _selectionIsPhone = false;

  _FileTab get _active => _tabs[_activeIndex];
  StreamSubscription<String>? _logSub;
  String? _pendingPhonePath;
  bool _transferMode = false;
  String _transferSourcePath = '';
  List<Map<String, dynamic>> _transferDialogEntries = [];
  Completer<String>? _transferCompleter;
  static const _historyPath = '/data/admin/FileTransferHistory.txt';
  bool _phoneConnected = false;
  List<String> _transferHistory = [];

  // subscribes to TransferState stream to rebuild the transfer card
  StreamSubscription<TransferSnapshot>? _transferStateSub;

  // initState — loads the home directory then the first tab's directory listing, subscribes to logStream for FL:FA phone replies, calls _loadHomeDirectory and _loadDirectory
  @override
  void initState() {
    super.initState();
    TransferState().ensureInit();
    _transferStateSub = TransferState().stream.listen((_) {
      if (mounted) setState(() {});
    });
    _loadHomeDirectory();
    _loadDirectory();
    _checkHistoryAndPhone();
    // subscribe to logStream and catch FL:FA phone listing replies 📱
    _logSub = Layer2Bridge().logStream.listen((line) {
      if (!line.contains('FL:FA|')) return;
      // parse the listing out of the log line
      final bracketStart = line.indexOf('[');
      if (bracketStart == -1) return;
      final raw = line.substring(bracketStart);
      if (_transferMode && _transferCompleter != null) {
        _transferCompleter!.complete(raw);
        _transferCompleter = null;
      } else {
        _applyPhoneListing(raw);
      }
    });

  }

  // _applyPhoneListing — parses [item.folder,item.file,...] reply and updates the active phone tab's entries
  void _applyPhoneListing(String raw) {
    // ignore stray empty reply — not a real listing 🛑
    if (raw.trim() == '[]') return;
    // strip [ ]
    String inner = raw.trim();
    if (inner.startsWith('[')) inner = inner.substring(1);
    if (inner.endsWith(']')) inner = inner.substring(0, inner.length - 1);
    if (inner.isEmpty) {
      // empty folder
      setState(() {
        for (final tab in _tabs) {
          if (tab.isPhone && tab.path == (_pendingPhonePath ?? '/')) {
            tab.entries = [];
          }
        }
      });
      return;
    }
    final items = inner.split(',');
    final entries = <Map<String, dynamic>>[];
    for (final item in items) {
      if (item.endsWith('.folder')) {
        entries.add({'name': item.substring(0, item.length - 7), 'is_folder': true});
      } else if (item.endsWith('.sym_folder')) {
        entries.add({'name': item.substring(0, item.length - 11), 'is_folder': true});
      } else if (item.endsWith('.sym_file')) {
        entries.add({'name': item.substring(0, item.length - 9), 'is_folder': false});
      } else if (item.endsWith('.file')) {
        entries.add({'name': item.substring(0, item.length - 5), 'is_folder': false});
      } else {
        entries.add({'name': item, 'is_folder': false});
      }
    }
    // sort: folders first then files, each group: symbols → numbers → a-z
    entries.sort((a, b) {
      final aIsFolder = a['is_folder'] as bool;
      final bIsFolder = b['is_folder'] as bool;
      if (aIsFolder != bIsFolder) return aIsFolder ? -1 : 1;
      final aName = (a['name'] as String).toLowerCase();
      final bName = (b['name'] as String).toLowerCase();
      return aName.compareTo(bName);
    });
    setState(() {
      for (final tab in _tabs) {
        if (tab.isPhone && tab.path == (_pendingPhonePath ?? '/')) {
          tab.entries = entries;
        }
      }
    });
  }

  // _loadHomeDirectory — calls the native channel to get the real logged-in user's home path, stores it in _homeDir
  Future<void> _loadHomeDirectory() async {
    final result = await _channel.invokeMethod<String>('getHomeDirectory');
    if (result != null) {
      setState(() => _homeDir = result);
    }
  }

  // _navigateTo — sets the active tab's path and reloads, calls _loadDirectory
  void _navigateTo(String path) {
    _active.path = path;
    _loadDirectory();
  }

  // _loadDirectory — for local tabs calls native channel; for phone tabs sends FL:FR via Layer2Bridge and waits for logStream reply
  Future<void> _loadDirectory() async {
    final tab = _active;
    if (tab.isPhone) {
      // fire FL:FR to phone and wait for _applyPhoneListing to handle reply 📱
      _pendingPhonePath = tab.path;
      Layer2Bridge().send('FL:FR|LA:AA|[${tab.path}]');
      return;
    }
    final result = await _channel.invokeMethod<List<Object?>>(
      'listDirectory',
      {'path': tab.path, 'show_hidden': tab.showHidden},
    );
    setState(() {
      tab.entries = (result ?? [])
          .map((e) => Map<String, dynamic>.from(e as Map))
          .toList();
    });
  }

  // _navigateToTypedPath — tries navigating to a manually typed path, shows an error and reverts if it fails, calls _loadDirectory
  Future<void> _navigateToTypedPath(String typedPath) async {
    final tab = _active;
    final oldPath = tab.path;
    try {
      tab.path = typedPath;
      final result = await _channel.invokeMethod<List<Object?>>(
        'listDirectory',
        {'path': tab.path, 'show_hidden': tab.showHidden},
      );
      if (result == null) throw Exception('Path not found');
      setState(() {
        tab.entries = result
            .map((e) => Map<String, dynamic>.from(e as Map))
            .toList();
        tab.isEditingPath = false;
      });
    } catch (e) {
      tab.path = oldPath;
      setState(() => tab.isEditingPath = false);
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          SnackBar(content: Text('Invalid path: $e')),
        );
      }
    }
  }

  // _buildPathEditField — returns a TextField pre-filled with the current path; Enter navigates, losing focus cancels
  Widget _buildPathEditField() {
    final tab = _active;
    final controller = TextEditingController(text: tab.path);
    final focusNode = FocusNode();
    focusNode.addListener(() {
      if (!focusNode.hasFocus && tab.isEditingPath) {
        setState(() => tab.isEditingPath = false);
      }
    });
    return TextField(
      controller: controller,
      focusNode: focusNode,
      autofocus: true,
      style: const TextStyle(color: Colors.white),
      decoration: const InputDecoration(isDense: true, border: InputBorder.none),
      onSubmitted: (value) => _navigateToTypedPath(value),
    );
  }

  // _goToParent — moves the active tab's path up one level and reloads, calls _loadDirectory
  void _goToParent() {
    final tab = _active;
    if (tab.path == '/') return;
    final parts = tab.path.split('/')..removeWhere((p) => p.isEmpty);
    parts.removeLast();
    tab.path = parts.isEmpty ? '/' : '/${parts.join('/')}';
    _loadDirectory();
  }

  // _openFolder — appends the folder name to the active tab's path and reloads, calls _loadDirectory
  void _openFolder(String name) {
    final tab = _active;
    tab.path = tab.path == '/' ? '/$name' : '${tab.path}/$name';
    _loadDirectory();
  }

  // _addTab — adds a new tab (fresh at "/", or a copy of the active tab if duplicate is true), switches to it, calls _loadDirectory
  void _addTab({bool duplicate = false}) {
    final newTab = duplicate
        ? _FileTab(path: _active.path, showHidden: _active.showHidden)
        : _FileTab();
    setState(() {
      _tabs.add(newTab);
      _activeIndex = _tabs.length - 1;
    });
    _loadDirectory();
  }

  // _closeTab — removes the tab at index; if it was the last tab, pops back to the main screen, otherwise picks a neighboring tab active
  void _closeTab(int index) {
    if (_tabs.length == 1) {
      Navigator.of(context).pop();
      return;
    }
    setState(() {
      _tabs.removeAt(index);
      if (_activeIndex >= _tabs.length) {
        _activeIndex = _tabs.length - 1;
      } else if (_activeIndex > index) {
        _activeIndex--;
      }
    });
  }

  // _handleKey — listens for Ctrl+H to toggle the active tab's showHidden and reload, calls _loadDirectory
  void _handleKey(KeyEvent event) {
    if (event is KeyDownEvent &&
        event.logicalKey == LogicalKeyboardKey.keyH &&
        HardwareKeyboard.instance.isControlPressed) {
      setState(() => _active.showHidden = !_active.showHidden);
      _loadDirectory();
    }
  }

  // _isSelected — returns true if the given full path is currently in _selectedItems
  bool _isSelected(String fullPath) {
    return _selectedItems.any((item) => item['path'] == fullPath);
  }

  // _toggleSelection — adds or removes an item from _selectedItems, enforces same-side rule, sets _selectionIsPhone on first item
  void _toggleSelection(String fullPath, String name) {
    setState(() {
      if (_isSelected(fullPath)) {
        _selectedItems.removeWhere((item) => item['path'] == fullPath);
        if (_selectedItems.isEmpty) _selectionIsPhone = false;
      } else {
        if (_selectedItems.isEmpty) {
          _selectionIsPhone = _active.isPhone;
        } else if (_active.isPhone != _selectionIsPhone) {
          return; // wrong side — reject 🚫
        }
        _selectedItems.add({'path': fullPath, 'name': name});
      }
    });
  }

  // _tabLabel — returns a short label for a tab based on its path's last segment
  String _tabLabel(_FileTab tab) {
    if (tab.path == '/') return '/';
    final parts = tab.path.split('/')..removeWhere((p) => p.isEmpty);
    return parts.isEmpty ? '/' : parts.last;
  }

  // _buildTabBar — returns the Chrome-style row of tab buttons plus the + button, calls _tabLabel
  Widget _buildTabBar() {
    return Container(
      height: 36,
      decoration: BoxDecoration(
        color: const Color(0xFF161616),
        borderRadius: BorderRadius.circular(10),
      ),
      child: Row(
        children: [
          Expanded(
            child: ListView.builder(
              scrollDirection: Axis.horizontal,
              itemCount: _tabs.length,
              itemBuilder: (context, index) {
                final isActive = index == _activeIndex;
                return GestureDetector(
                  onTap: () => setState(() => _activeIndex = index),
                  child: Container(
                    margin: const EdgeInsets.symmetric(horizontal: 2, vertical: 4),
                    padding: const EdgeInsets.symmetric(horizontal: 10),
                    decoration: BoxDecoration(
                      color: isActive ? const Color(0xFF2D2D2D) : Colors.transparent,
                      borderRadius: BorderRadius.circular(6),
                    ),
                    child: Row(
                      mainAxisSize: MainAxisSize.min,
                      children: [
                        Text(
                          _tabLabel(_tabs[index]),
                          style: const TextStyle(color: Colors.white, fontSize: 12),
                        ),
                        const SizedBox(width: 6),
                        GestureDetector(
                          onTap: () => _closeTab(index),
                          child: const Icon(Icons.close, color: Colors.white54, size: 14),
                        ),
                      ],
                    ),
                  ),
                );
              },
            ),
          ),
          GestureDetector(
            onTap: () {
              final shiftHeld = HardwareKeyboard.instance.isShiftPressed;
              _addTab(duplicate: shiftHeld);
            },
            child: const Padding(
              padding: EdgeInsets.symmetric(horizontal: 10),
              child: Icon(Icons.add, color: Colors.white70, size: 18),
            ),
          ),
        ],
      ),
    );
  }

  // _buildTransferCard — bottom bar showing live transfer state (progress, pause, cancel, done).
  Widget _buildTransferCard() {
    final snap = TransferState().snapshot;
    if (!snap.isActive && !snap.isDone) return const SizedBox.shrink();
    return Container(
      margin: const EdgeInsets.fromLTRB(8, 4, 8, 4),
      padding: const EdgeInsets.fromLTRB(12, 10, 12, 10),
      decoration: BoxDecoration(
        color: const Color(0xFF252525),
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: Colors.cyanAccent.withOpacity(0.35)),
      ),
      child: Row(
        children: [
          Icon(
            snap.isDone ? Icons.check_circle : Icons.swap_vert,
            color: snap.isDone ? Colors.greenAccent : Colors.cyanAccent,
            size: 20,
          ),
          const SizedBox(width: 10),
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              mainAxisSize: MainAxisSize.min,
              children: [
                Text(
                  snap.isDone
                      ? 'Transfer Complete'
                      : (snap.statusLine.isNotEmpty
                          ? snap.statusLine
                          : 'Transfer in Progress'),
                  style: const TextStyle(
                    color: Colors.white,
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                  ),
                ),
                const SizedBox(height: 4),
                if (!snap.isDone)
                  Text(
                    snap.total == 0
                        ? 'Starting...'
                        : '${snap.current} / ${snap.total} packets',
                    style: const TextStyle(color: Colors.white54, fontSize: 10),
                  ),
              ],
            ),
          ),
          const SizedBox(width: 8),
          if (!snap.isDone)
            SizedBox(
              width: 100,
              child: snap.total > 0
                  ? LinearProgressIndicator(
                      value: snap.current / snap.total,
                      backgroundColor: Colors.white10,
                      color: Colors.cyanAccent,
                      minHeight: 4,
                    )
                  : const LinearProgressIndicator(
                      backgroundColor: Colors.white10,
                      color: Colors.cyanAccent,
                      minHeight: 4,
                    ),
            ),
          const SizedBox(width: 8),
          if (!snap.isDone)
            GestureDetector(
              onTap: () => TransferState().pause(),
              child: Container(
                padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
                decoration: BoxDecoration(
                  color: snap.isRed
                      ? const Color(0xFFDD4646)
                      : const Color(0xFF3A3A3A),
                  borderRadius: BorderRadius.circular(6),
                ),
                child: const Text(
                  'Pause',
                  style: TextStyle(
                    color: Colors.white,
                    fontSize: 11,
                    fontWeight: FontWeight.w600,
                  ),
                ),
              ),
            ),
          const SizedBox(width: 6),
          if (!snap.isDone)
            GestureDetector(
              onTap: () {
                _cancelTransferAndHardCheck();
                TransferState().dismiss();
              },
              child: Container(
                padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
                decoration: BoxDecoration(
                  color: const Color(0xFF3A3A3A),
                  borderRadius: BorderRadius.circular(6),
                ),
                child: const Text(
                  'Cancel',
                  style: TextStyle(
                    color: Colors.white,
                    fontSize: 11,
                    fontWeight: FontWeight.w600,
                  ),
                ),
              ),
            ),
          if (snap.isDone &&
              snap.label.isNotEmpty &&
              !_transferHistory.contains(snap.label))
            Padding(
              padding: const EdgeInsets.only(right: 6),
              child: GestureDetector(
                onTap: () {
                  _saveLabelToHistory(snap.label);
                  TransferState().dismiss();
                },
                child: Container(
                  padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
                  decoration: BoxDecoration(
                    color: const Color(0xFF0EFF00).withOpacity(0.2),
                    borderRadius: BorderRadius.circular(6),
                    border: Border.all(color: const Color(0xFF0EFF00).withOpacity(0.5)),
                  ),
                  child: const Text(
                    'Save',
                    style: TextStyle(
                      color: Color(0xFF0EFF00),
                      fontSize: 11,
                      fontWeight: FontWeight.w600,
                    ),
                  ),
                ),
              ),
            ),
          if (snap.isDone)
            GestureDetector(
              onTap: () => TransferState().dismiss(),
              child: Container(
                padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
                decoration: BoxDecoration(
                  color: const Color(0xFF3A3A3A),
                  borderRadius: BorderRadius.circular(6),
                ),
                child: const Text(
                  'OK',
                  style: TextStyle(
                    color: Colors.white,
                    fontSize: 11,
                    fontWeight: FontWeight.w600,
                  ),
                ),
              ),
            ),
        ],
      ),
    );
  }

  // build — returns Scaffold with the tab bar, sidebar, and active tab's browser, wrapped in a KeyboardListener for Ctrl+H
  @override
  Widget build(BuildContext context) {
    return KeyboardListener(
      focusNode: _focusNode,
      autofocus: true,
      onKeyEvent: _handleKey,
      child: ClipRRect(
        borderRadius: BorderRadius.circular(12),
        child: Scaffold(
          backgroundColor: const Color(0xFF1E1E1E),
          body: SafeArea(
            child: Column(
              children: [
                _buildTabBar(),
                _buildSelectionBar(),
                _buildTransferCard(),
                Expanded(
                  child: Row(
                    children: [
                      Container(
                        width: 160,
                        decoration: BoxDecoration(
                          color: const Color(0xFF252525),
                          borderRadius: BorderRadius.circular(10),
                        ),
                        child: Column(
                          children: [
                            const SizedBox(height: 8),
                            _sidebarItem(Icons.home, 'Home', _homeDir),
                            _sidebarItem(Icons.download, 'Downloads', '$_homeDir/Downloads'),
                            _sidebarItem(Icons.description, 'Documents', '$_homeDir/Documents'),
                            _sidebarItem(Icons.video_library, 'Videos', '$_homeDir/Videos'),
                            const Divider(color: Colors.white24, height: 16),
                            // Phone tab button — opens a new phone tab at root 📱
                            ListTile(
                              leading: const Icon(Icons.phone_android, color: Colors.white70, size: 20),
                              title: const Text('Phone', style: TextStyle(color: Colors.white, fontSize: 13)),
                              onTap: () {
                                final phoneTab = _FileTab(path: '/', isPhone: true);
                                setState(() {
                                  _tabs.add(phoneTab);
                                  _activeIndex = _tabs.length - 1;
                                });
                                _loadDirectory();
                              },
                            ),
                            if (_phoneConnected && _transferHistory.isNotEmpty)
                              ListTile(
                                leading: const Icon(Icons.history, color: Colors.white70, size: 20),
                                title: const Text('History', style: TextStyle(color: Colors.white, fontSize: 13)),
                                onTap: () async {
                                  final selected = await showDialog<String>(
                                    context: context,
                                    builder: (context) => AlertDialog(
                                      backgroundColor: const Color(0xFF2D2D2D),
                                      title: const Text('Transfer History', style: TextStyle(color: Colors.white)),
                                      content: SizedBox(
                                        width: 400,
                                        height: 300,
                                        child: ListView.builder(
                                          itemCount: _transferHistory.length,
                                          itemBuilder: (context, index) {
                                            return ListTile(
                                              title: Text(
                                                _transferHistory[index],
                                                style: const TextStyle(color: Colors.white, fontSize: 11),
                                              ),
                                              onTap: () => Navigator.of(context).pop(_transferHistory[index]),
                                            );
                                          },
                                        ),
                                      ),
                                      actions: [
                                        TextButton(
                                          onPressed: () => Navigator.of(context).pop(),
                                          child: const Text('Close'),
                                        ),
                                      ],
                                    ),
                                  );
                                  if (selected == null || !mounted) return;
                                  final parts = selected.split(' → ');
                                  if (parts.length != 2) return;
                                  final confirmed = await showDialog<bool>(
                                    context: context,
                                    builder: (context) => AlertDialog(
                                      backgroundColor: const Color(0xFF2D2D2D),
                                      title: const Text('Retry Transfer?', style: TextStyle(color: Colors.white)),
                                      content: Text(
                                        'Send again?\n${parts[0]}\n→ ${parts[1]}',
                                        style: const TextStyle(color: Colors.white70, fontSize: 11),
                                      ),
                                      actions: [
                                        TextButton(onPressed: () => Navigator.of(context).pop(false), child: const Text('No')),
                                        TextButton(onPressed: () => Navigator.of(context).pop(true), child: const Text('Yes')),
                                      ],
                                    ),
                                  );
                                  if (confirmed == true) {
                                    await _retryTransfer(parts[0].trim(), parts[1].trim());
                                  }
                                },
                              ),
                          ],
                        ),
                      ),
                      Expanded(
                        child: Column(
                          children: [
                            Row(
                              children: [
                                IconButton(
                                  icon: const Icon(Icons.arrow_upward, color: Colors.white),
                                  onPressed: _goToParent,
                                ),
                                Expanded(
                                  child: _active.isEditingPath
                                      ? _buildPathEditField()
                                      : GestureDetector(
                                          onTap: () => setState(() => _active.isEditingPath = true),
                                          child: Text(
                                            _active.path,
                                            style: const TextStyle(color: Colors.white),
                                          ),
                                        ),
                                ),
                              ],
                            ),
                            Expanded(
                              child: GestureDetector(
                                behavior: HitTestBehavior.opaque,
                                child: ListView.builder(
                                  itemCount: _active.entries.length,
                                  itemBuilder: (context, index) {
                                    final entry = _active.entries[index];
                                    final name = entry['name'] as String;
                                    final isFolder = entry['is_folder'] as bool;
                                    final entryFullPath = _active.path == '/' ? '/$name' : '${_active.path}/$name';
                                    final selected = _isSelected(entryFullPath);
                                    return GestureDetector(
                                      onSecondaryTapDown: (details) =>
                                          _showContextMenu(context, details.globalPosition, name, isFolder),
                                      child: ListTile(
                                        leading: GestureDetector(
                                          onTap: () => _toggleSelection(entryFullPath, name),
                                          child: Container(
                                            decoration: BoxDecoration(
                                              border: selected ? Border.all(color: Colors.blue, width: 2) : null,
                                              borderRadius: BorderRadius.circular(4),
                                            ),
                                            child: Icon(
                                              isFolder ? Icons.folder : Icons.insert_drive_file,
                                              color: Colors.white70,
                                            ),
                                          ),
                                        ),
                                        title: Text(name, style: const TextStyle(color: Colors.white)),
                                        onTap: isFolder ? () => _openFolder(name) : null,
                                      ),
                                    );
                                  },
                                ),
                              ),
                            ),
                          ],
                        ),
                      ),
                    ],
                  ),
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }

  // _checkHistoryAndPhone — reads history file, if not empty pings phone via echo, shows history button if phone replies
  Future<void> _checkHistoryAndPhone() async {
    final file = File(_historyPath);
    if (!file.existsSync()) return;
    final content = file.readAsStringSync().trim();
    if (content.isEmpty) return;
    final lines = content.split('\n').where((l) => l.trim().isNotEmpty).toList();
    if (lines.isEmpty) return;

    final echoCompleter = Completer<bool>();
    final sub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('cm:eca') && !echoCompleter.isCompleted) {
        echoCompleter.complete(true);
      }
    });
    Layer2Bridge().send('cm:ecs|LA:AA|historyping');
    final replied = await echoCompleter.future.timeout(
      const Duration(seconds: 3),
      onTimeout: () => false,
    );
    sub.cancel();

    if (!mounted) return;
    setState(() {
      _phoneConnected = replied;
      _transferHistory = lines;
    });
  }

  // _saveToHistory — appends pc→phone path line to history file
  void _saveToHistory(String pcPath, String phonePath) {
    final file = File(_historyPath);
    file.parent.createSync(recursive: true);
    file.writeAsStringSync(
      '$pcPath → $phonePath\n',
      mode: FileMode.append,
    );
  }

  // _saveLabelToHistory — appends a pre-formatted "from → to" label to history and refreshes sidebar.
  void _saveLabelToHistory(String label) {
    final file = File(_historyPath);
    file.parent.createSync(recursive: true);
    file.writeAsStringSync(
      '$label\n',
      mode: FileMode.append,
    );
    setState(() {
      _transferHistory = [..._transferHistory, label];
    });
    _checkHistoryAndPhone();
  }

  // _retryTransfer — fires transfer straight to known destination, no picker, no ping
  Future<void> _retryTransfer(String pcPath, String phonePath) async {
    // straight to sending — no picker needed, destination already known! 🎯
    Layer2Bridge().send('FL:SN|LA:AA|[$pcPath]:[$phonePath]');

    final acceptCompleter = Completer<bool>();
    final acceptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('FL:SN|') && line.contains('accepted')) {
        if (!acceptCompleter.isCompleted) acceptCompleter.complete(true);
      }
    });
    final accepted = await acceptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    acceptSub.cancel();

    if (!accepted) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Phone rejected transfer')),
        );
      }
      return;
    }

    await Future.delayed(const Duration(seconds: 1));
    Layer2Bridge().sendCommand('FILE_U');

    final pathPromptCompleter = Completer<bool>();
    final pathPromptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('📋 command:') && line.contains('enter path')) {
        if (!pathPromptCompleter.isCompleted) pathPromptCompleter.complete(true);
      }
    });
    final gotPrompt = await pathPromptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    pathPromptSub.cancel();

    if (!gotPrompt) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Daemon did not respond')),
        );
      }
      return;
    }

    TransferState().setLabel('$pcPath → $phonePath');
    Layer2Bridge().sendCommand('[$pcPath]:[$phonePath]');
  }

  // dispose — cleans up the focus node and logStream subscription
  @override
  void dispose() {
    _logSub?.cancel();
    _transferStateSub?.cancel();
    _transferCompleter?.complete('');
    _focusNode.dispose();
    super.dispose();
  }

  // _cancelTransferAndHardCheck — hardChecks PC daemon, waits for it to come back, then tells phone to hardCheck its own daemon via cm:hcd. calls: Layer2Bridge().hardCheck, Layer2Bridge().send.
  Future<void> _cancelTransferAndHardCheck() async {
    Layer2Bridge().killLocalBlaster();
    Layer2Bridge().send('cm:hcd|LA:AA|0');
  }

  // _showContextMenu — shows a blurred-background popup (DAC, Rename, Delete, Symlink) at the given position for the given item name
  void _showContextMenu(BuildContext context, Offset position, String name, bool isFolder) async {
    final selected = await showGeneralDialog<String>(
      context: context,
      barrierDismissible: true,
      barrierLabel: 'context menu',
      barrierColor: Colors.transparent,
      pageBuilder: (context, anim1, anim2) {
        return Stack(
          children: [
            GestureDetector(
              onTap: () => Navigator.of(context).pop(),
              child: Container(color: Colors.black.withOpacity(0.1)),
            ),
            Positioned(
              left: position.dx,
              top: position.dy,
              child: Material(
                color: const Color(0xFF2D2D2D),
                borderRadius: BorderRadius.circular(8),
                child: SizedBox(
                  width: 220,
                  child: Column(
                    mainAxisSize: MainAxisSize.min,
                    children: [
                      if (!_active.isPhone && !isFolder) _menuOption(context, 'transfer', 'Transfer to Phone'),
                      if (_active.isPhone && !isFolder) _menuOption(context, 'pull', 'Pull to PC'),
                      _menuOption(context, 'dac', 'DAC'),
                      _menuOption(context, 'symlink', 'Symlink'),
                      _menuOption(context, 'rename', 'Rename'),
                      _menuOption(context, 'delete', 'Delete'),
                    ],
                  ),
                ),
              ),
            ),
          ],
        );
      },
    );
    final fullPath = _active.path == '/' ? '/$name' : '${_active.path}/$name';
    if (selected == 'transfer') {
      await _showTransferDialog(fullPath);
    } else if (selected == 'pull') {
      await _showPullDialog(fullPath);
    } else if (selected == 'symlink') {
      await Navigator.of(context).push(
        MaterialPageRoute(builder: (_) => SymlinkDestinationPage(targetPath: fullPath)),
      );
      _loadDirectory();
    } else if (selected == 'dac') {
      final entry = _active.entries.firstWhere((e) => e['name'] == name);
      await _showDacDialog(fullPath, entry['is_folder'] as bool);
    } else if (selected == 'rename') {
      await _showRenameDialog(fullPath, name);
    } else if (selected == 'delete') {
      await _showDeleteConfirm(fullPath, name);
    }
  }

  // _showDacDialog — fetches current permissions/users/groups, shows a small popup with the 3x3 rwx grid, owner/group dropdowns, and (for folders) a recursive toggle, applies via setFilePermissions
  Future<void> _showDacDialog(String fullPath, bool isFolder) async {
    final perms = await _channel.invokeMethod<Map>('getFilePermissions', {'path': fullPath});
    final users = await _channel.invokeMethod<List<Object?>>('listUsers');
    final groups = await _channel.invokeMethod<List<Object?>>('listGroups');
    if (perms == null) return;

    bool ownerRead = perms['owner_read'] as bool;
    bool ownerWrite = perms['owner_write'] as bool;
    bool ownerExec = perms['owner_execute'] as bool;
    bool groupRead = perms['group_read'] as bool;
    bool groupWrite = perms['group_write'] as bool;
    bool groupExec = perms['group_execute'] as bool;
    bool otherRead = perms['other_read'] as bool;
    bool otherWrite = perms['other_write'] as bool;
    bool otherExec = perms['other_execute'] as bool;
    String owner = perms['owner'] as String;
    String group = perms['group'] as String;
    bool recursive = false;

    final userList = (users ?? []).cast<String>();
    final groupList = (groups ?? []).cast<String>();
    if (!userList.contains(owner)) userList.add(owner);
    if (!groupList.contains(group)) groupList.add(group);

    final applied = await showDialog<bool>(
      context: context,
      builder: (context) => StatefulBuilder(
        builder: (context, setDialogState) => AlertDialog(
          backgroundColor: const Color(0xFF2D2D2D),
          title: const Text('DAC Permissions', style: TextStyle(color: Colors.white)),
          content: SizedBox(
            width: 320,
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: [
                Table(
                  children: [
                    const TableRow(children: [
                      SizedBox(),
                      Center(child: Text('R', style: TextStyle(color: Colors.white))),
                      Center(child: Text('W', style: TextStyle(color: Colors.white))),
                      Center(child: Text('X', style: TextStyle(color: Colors.white))),
                    ]),
                    TableRow(children: [
                      const Text('Owner', style: TextStyle(color: Colors.white)),
                      Checkbox(value: ownerRead, onChanged: (v) => setDialogState(() => ownerRead = v!)),
                      Checkbox(value: ownerWrite, onChanged: (v) => setDialogState(() => ownerWrite = v!)),
                      Checkbox(value: ownerExec, onChanged: (v) => setDialogState(() => ownerExec = v!)),
                    ]),
                    TableRow(children: [
                      const Text('Group', style: TextStyle(color: Colors.white)),
                      Checkbox(value: groupRead, onChanged: (v) => setDialogState(() => groupRead = v!)),
                      Checkbox(value: groupWrite, onChanged: (v) => setDialogState(() => groupWrite = v!)),
                      Checkbox(value: groupExec, onChanged: (v) => setDialogState(() => groupExec = v!)),
                    ]),
                    TableRow(children: [
                      const Text('Other', style: TextStyle(color: Colors.white)),
                      Checkbox(value: otherRead, onChanged: (v) => setDialogState(() => otherRead = v!)),
                      Checkbox(value: otherWrite, onChanged: (v) => setDialogState(() => otherWrite = v!)),
                      Checkbox(value: otherExec, onChanged: (v) => setDialogState(() => otherExec = v!)),
                    ]),
                  ],
                ),
                const SizedBox(height: 12),
                DropdownButton<String>(
                  value: owner,
                  dropdownColor: const Color(0xFF2D2D2D),
                  isExpanded: true,
                  items: userList
                      .map((u) => DropdownMenuItem(value: u, child: Text(u, style: const TextStyle(color: Colors.white))))
                      .toList(),
                  onChanged: (v) => setDialogState(() => owner = v!),
                ),
                DropdownButton<String>(
                  value: group,
                  dropdownColor: const Color(0xFF2D2D2D),
                  isExpanded: true,
                  items: groupList
                      .map((g) => DropdownMenuItem(value: g, child: Text(g, style: const TextStyle(color: Colors.white))))
                      .toList(),
                  onChanged: (v) => setDialogState(() => group = v!),
                ),
                if (isFolder)
                  CheckboxListTile(
                    value: recursive,
                    onChanged: (v) => setDialogState(() => recursive = v!),
                    title: const Text('Apply to all subfolders and files too',
                        style: TextStyle(color: Colors.white, fontSize: 12)),
                    controlAffinity: ListTileControlAffinity.leading,
                  ),
              ],
            ),
          ),
          actions: [
            TextButton(onPressed: () => Navigator.of(context).pop(false), child: const Text('Cancel')),
            TextButton(onPressed: () => Navigator.of(context).pop(true), child: const Text('Apply')),
          ],
        ),
      ),
    );

    if (applied == true) {
      await _channel.invokeMethod('setFilePermissions', {
        'path': fullPath,
        'owner': owner,
        'group': group,
        'owner_read': ownerRead,
        'owner_write': ownerWrite,
        'owner_execute': ownerExec,
        'group_read': groupRead,
        'group_write': groupWrite,
        'group_execute': groupExec,
        'other_read': otherRead,
        'other_write': otherWrite,
        'other_execute': otherExec,
        'recursive': recursive,
      });
      _loadDirectory();
    }
  }

  // _showRenameDialog — shows a text-field dialog pre-filled with the current name, renames on confirm, calls _loadDirectory
  Future<void> _showRenameDialog(String fullPath, String currentName) async {
    final controller = TextEditingController(text: currentName);
    final newName = await showDialog<String>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: const Color(0xFF2D2D2D),
        title: const Text('Rename', style: TextStyle(color: Colors.white)),
        content: TextField(
          controller: controller,
          style: const TextStyle(color: Colors.white),
          autofocus: true,
        ),
        actions: [
          TextButton(onPressed: () => Navigator.of(context).pop(), child: const Text('Cancel')),
          TextButton(
            onPressed: () => Navigator.of(context).pop(controller.text),
            child: const Text('Confirm'),
          ),
        ],
      ),
    );
    if (newName != null && newName.isNotEmpty && newName != currentName) {
      final parentPath = _active.path;
      final newPath = parentPath == '/' ? '/$newName' : '$parentPath/$newName';
      final ok = await _channel.invokeMethod<bool>('renamePath', {
        'old_path': fullPath,
        'new_path': newPath,
      });
      if (ok != true && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('Rename failed')),
        );
      }
      _loadDirectory();
    }
  }

  // _showDeleteConfirm — shows a confirmation dialog, deletes on confirm, calls _loadDirectory
  Future<void> _showDeleteConfirm(String fullPath, String name) async {
    final confirmed = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: const Color(0xFF2D2D2D),
        title: const Text('Delete', style: TextStyle(color: Colors.white)),
        content: Text(
          'Are you sure you want to delete "$name"?',
          style: const TextStyle(color: Colors.white70),
        ),
        actions: [
          TextButton(onPressed: () => Navigator.of(context).pop(false), child: const Text('Cancel')),
          TextButton(
            onPressed: () => Navigator.of(context).pop(true),
            child: const Text('Delete', style: TextStyle(color: Colors.red)),
          ),
        ],
      ),
    );
    if (confirmed == true) {
      final ok = await _channel.invokeMethod<bool>('deletePath', {'path': fullPath});
      if (ok != true && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('Delete failed')),
        );
      }
      _loadDirectory();
    }
  }

  // _menuOption — returns one tappable row in the context menu, closes the dialog returning its value on tap
  Widget _menuOption(BuildContext context, String value, String label) {
    return InkWell(
      onTap: () => Navigator.of(context).pop(value),
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 10),
        child: Align(
          alignment: Alignment.centerLeft,
          child: Text(label, style: const TextStyle(color: Colors.white, fontSize: 13)),
        ),
      ),
    );
  }

  // _pickPhoneDestination — shared phone folder picker loop, returns chosen phone folder path or null if cancelled. calls: Layer2Bridge().send, _transferCompleter.
  Future<String?> _pickPhoneDestination() async {
    String currentPhonePath = '/';
    while (true) {
      // request phone listing for currentPhonePath 📱
      _transferCompleter = Completer<String>();
      Layer2Bridge().send('FL:FR|LA:AA|[$currentPhonePath]');
      final raw = await _transferCompleter!.future.timeout(
        const Duration(seconds: 2),
        onTimeout: () => '',
      );
      if (raw.isEmpty) {
        if (mounted) {
          ScaffoldMessenger.of(context).showSnackBar(
            const SnackBar(content: Text('❌ Phone not connected')),
          );
        }
        return null;
      }
      // parse listing
      String inner = raw.trim();
      if (inner.startsWith('[')) inner = inner.substring(1);
      if (inner.endsWith(']')) inner = inner.substring(0, inner.length - 1);
      final items = inner.isEmpty ? <String>[] : inner.split(',');
      _transferDialogEntries = [];
      for (final item in items) {
        if (item.endsWith('.folder')) {
          _transferDialogEntries.add({'name': item.substring(0, item.length - 7), 'is_folder': true});
        } else if (item.endsWith('.sym_folder')) {
          _transferDialogEntries.add({'name': item.substring(0, item.length - 11), 'is_folder': true});
        } else if (item.endsWith('.sym_file')) {
          _transferDialogEntries.add({'name': item.substring(0, item.length - 9), 'is_folder': false});
        } else if (item.endsWith('.file')) {
          _transferDialogEntries.add({'name': item.substring(0, item.length - 5), 'is_folder': false});
        } else {
          _transferDialogEntries.add({'name': item, 'is_folder': false});
        }
      }
      // sort: folders first then files
      _transferDialogEntries.sort((a, b) {
        final aIsFolder = a['is_folder'] as bool;
        final bIsFolder = b['is_folder'] as bool;
        if (aIsFolder != bIsFolder) return aIsFolder ? -1 : 1;
        return (a['name'] as String).toLowerCase().compareTo((b['name'] as String).toLowerCase());
      });
      // show picker dialog
      final action = await showDialog<String?>(
        context: context,
        builder: (context) => StatefulBuilder(
          builder: (context, setState) => AlertDialog(
            backgroundColor: const Color(0xFF2D2D2D),
            title: Text(currentPhonePath, style: const TextStyle(color: Colors.white, fontSize: 12)),
            content: SizedBox(
              width: 300,
              height: 400,
              child: Column(
                children: [
                  if (currentPhonePath != '/')
                    ListTile(
                      leading: const Icon(Icons.arrow_upward, color: Colors.white),
                      title: const Text('..', style: TextStyle(color: Colors.white)),
                      onTap: () => Navigator.of(context).pop('parent'),
                    ),
                  Expanded(
                    child: ListView.builder(
                      itemCount: _transferDialogEntries.length,
                      itemBuilder: (context, index) {
                        final entry = _transferDialogEntries[index];
                        final name = entry['name'] as String;
                        final isFolder = entry['is_folder'] as bool;
                        return ListTile(
                          leading: Icon(
                            isFolder ? Icons.folder : Icons.insert_drive_file,
                            color: Colors.white70,
                          ),
                          title: Text(name, style: const TextStyle(color: Colors.white)),
                          onTap: isFolder ? () => Navigator.of(context).pop('open:$name') : null,
                        );
                      },
                    ),
                  ),
                ],
              ),
            ),
            actions: [
              TextButton(onPressed: () => Navigator.of(context).pop('cancel'), child: const Text('Cancel')),
              TextButton(onPressed: () => Navigator.of(context).pop('send'), child: const Text('Send Here')),
            ],
          ),
        ),
      );
      if (action == null || action == 'cancel') return null;
      if (action == 'parent') {
        if (currentPhonePath == '/') return null;
        final parts = currentPhonePath.split('/')..removeWhere((p) => p.isEmpty);
        parts.removeLast();
        currentPhonePath = parts.isEmpty ? '/' : '/${parts.join('/')}';
      } else if (action.startsWith('open:')) {
        final folderName = action.substring(5);
        currentPhonePath = currentPhonePath == '/' ? '/$folderName' : '$currentPhonePath/$folderName';
      } else if (action == 'send') {
        return currentPhonePath;
      }
    }
  }

  // _showTransferDialog — picks phone destination via _pickPhoneDestination, sends FL:SN, waits accepted, sends FILE_U, waits enter path, sends path, shows progress. calls: _pickPhoneDestination, Layer2Bridge().send, Layer2Bridge().sendCommand, _showProgressDialog.
  Future<void> _showTransferDialog(String sourceFilePath) async {
    _transferMode = true;
    _transferSourcePath = sourceFilePath;
    _transferDialogEntries = [];

    final chosenFolder = await _pickPhoneDestination();
    _transferMode = false;
    if (chosenFolder == null) return;

    final fileName = sourceFilePath.split('/').last;
    final phoneDest = '$chosenFolder/$fileName';

    // send FL:SN to phone 📱
    Layer2Bridge().send('FL:SN|LA:AA|[$sourceFilePath]:[$phoneDest]');

    // wait for phone to reply accepted 🔁
    final acceptCompleter = Completer<bool>();
    final acceptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('FL:SN|') && line.contains('accepted')) {
        if (!acceptCompleter.isCompleted) acceptCompleter.complete(true);
      }
    });
    final accepted = await acceptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    acceptSub.cancel();

    if (!accepted) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Phone rejected transfer')),
        );
      }
      return;
    }

    // wait 1 second for phone daemon to get ready ⏳
    await Future.delayed(const Duration(seconds: 1));

    // send FILE_U to PC daemon command socket 🔌
    Layer2Bridge().sendCommand('FILE_U');

    // wait for daemon to say "enter path" 📋
    final pathPromptCompleter = Completer<bool>();
    final pathPromptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('📋 command:') && line.contains('enter path')) {
        if (!pathPromptCompleter.isCompleted) pathPromptCompleter.complete(true);
      }
    });
    final gotPrompt = await pathPromptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    pathPromptSub.cancel();

    if (!gotPrompt) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Daemon did not respond')),
        );
      }
      return;
    }

    // register label + send [pc_path]:[phone_dest]
    TransferState().setLabel('$sourceFilePath → $phoneDest');
    Layer2Bridge().sendCommand('[$sourceFilePath]:[$phoneDest]');
  }

  // _showCompactTransferDialog — FL:SNC multi-file flow: sends FL:SNC to check phone ready, archives selected items into /data/admin/.temp/compact.zip (no compression), sends FILE_U, waits enter path, sends compact.zip paths, on FILETRANSUC deletes compact.zip. calls: _pickPhoneDestination, Layer2Bridge().send, Layer2Bridge().sendCommand, _showProgressDialog.
  Future<void> _showCompactTransferDialog() async {
    if (_selectedItems.isEmpty) return;
    _transferMode = true;
    _transferDialogEntries = [];

    // pick phone destination folder first 📱
    final chosenFolder = await _pickPhoneDestination();
    _transferMode = false;
    if (chosenFolder == null) return;

    const pcArchivePath = '/data/admin/.temp/compact.zip';
    final phoneDest = '$chosenFolder/compact.zip';

    // send FL:SNC to phone to check if ready 📡
    Layer2Bridge().send('FL:SNC|LA:AA|[$pcArchivePath]:[$phoneDest]');

    // wait for FL:SNCA|AA:LA|accepted 🔁
    final acceptCompleter = Completer<bool>();
    final acceptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('FL:SNC|') && line.contains('accepted')) {
        if (!acceptCompleter.isCompleted) acceptCompleter.complete(true);
      }
    });
    final accepted = await acceptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    acceptSub.cancel();

    if (!accepted) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Phone not ready for compact transfer')),
        );
      }
      return;
    }

    // wait 600ms for phone to get ready after accepted 😴
    await Future.delayed(const Duration(milliseconds: 600));

    // archive all selected items into compact.zip — no compression, pure archive 📦
    final tempDir = Directory('/data/admin/.temp');
    if (!tempDir.existsSync()) tempDir.createSync(recursive: true);
    // delete stale archive if exists 🗑️
    final archiveFile = File(pcArchivePath);
    if (archiveFile.existsSync()) archiveFile.deleteSync();

    // build zip command: cd into each item's parent so item itself is root in archive, preserving internal structure 📦
    final zipParts = _selectedItems.map((e) {
      final itemPath = e['path']!;
      final parent = itemPath.substring(0, itemPath.lastIndexOf('/'));
      final name = itemPath.substring(itemPath.lastIndexOf('/') + 1);
      return 'cd "$parent" && zip -0 -r -g "$pcArchivePath" "$name"';
    }).join(' && ');
    final zipResult = await Process.run('bash', ['-c', zipParts]);

    if (zipResult.exitCode != 0 || !archiveFile.existsSync()) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Archiving failed')),
        );
      }
      return;
    }

    // wait 1 second for phone daemon to get ready ⏳
    await Future.delayed(const Duration(seconds: 1));

    // send FILE_U to PC daemon command socket 🔌
    Layer2Bridge().sendCommand('FILE_U');

    // wait for daemon to say "enter path" 📋
    final pathPromptCompleter = Completer<bool>();
    final pathPromptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('📋 command:') && line.contains('enter path')) {
        if (!pathPromptCompleter.isCompleted) pathPromptCompleter.complete(true);
      }
    });
    final gotPrompt = await pathPromptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    pathPromptSub.cancel();

    if (!gotPrompt) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Daemon did not respond')),
        );
      }
      return;
    }

    // register cleanup — delete compact.zip once FILETRANSUC fires
    TransferState().setCleanup(() {
      final f = File(pcArchivePath);
      if (f.existsSync()) f.deleteSync();
      Layer2Bridge().pushLog('compact.zip cleaned up');
    });
    // register label + send compact.zip paths
    TransferState().setLabel('${_selectedItems.length} items → $phoneDest');
    Layer2Bridge().sendCommand('[$pcArchivePath]:[$phoneDest]');
  }


  // _buildSelectionBar — header box showing selected file chips, right-click on box shows Transfer to Phone option. calls: _showCompactTransferDialog.
  Widget _buildSelectionBar() {
    if (_selectedItems.isEmpty) return const SizedBox.shrink();
    return GestureDetector(
      onSecondaryTapDown: (details) async {
        final action = await showGeneralDialog<String>(
          context: context,
          barrierDismissible: true,
          barrierLabel: 'sel menu',
          barrierColor: Colors.transparent,
          pageBuilder: (context, anim1, anim2) => Stack(
            children: [
              GestureDetector(
                onTap: () => Navigator.of(context).pop(),
                child: Container(color: Colors.black.withOpacity(0.1)),
              ),
              Positioned(
                left: details.globalPosition.dx,
                top: details.globalPosition.dy,
                child: Material(
                  color: const Color(0xFF2D2D2D),
                  borderRadius: BorderRadius.circular(8),
                  child: SizedBox(
                    width: 200,
                    child: _selectionIsPhone
                        ? _menuOption(context, 'rcc_pull', 'Pull to PC')
                        : _menuOption(context, 'compact_transfer', 'Transfer to Phone'),
                  ),
                ),
              ),
            ],
          ),
        );
        if (action == 'compact_transfer') await _showCompactTransferDialog();
        if (action == 'rcc_pull') await _showRccDialog();
      },
      child: Container(
        width: double.infinity,
        margin: const EdgeInsets.symmetric(horizontal: 8, vertical: 4),
        padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 6),
        decoration: BoxDecoration(
          color: const Color(0xFF252525),
          border: Border.all(color: Colors.white24),
          borderRadius: BorderRadius.circular(8),
        ),
        child: SingleChildScrollView(
          scrollDirection: Axis.horizontal,
          child: Row(
            children: _selectedItems.map((item) {
              return Container(
                margin: const EdgeInsets.only(right: 6),
                padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 4),
                decoration: BoxDecoration(
                  color: const Color(0xFF3A3A3A),
                  borderRadius: BorderRadius.circular(6),
                  border: Border.all(color: Colors.blue.withOpacity(0.5)),
                ),
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    Text(
                      item['name'] ?? '',
                      style: const TextStyle(color: Colors.white, fontSize: 11),
                    ),
                    const SizedBox(width: 6),
                    GestureDetector(
                      onTap: () => setState(() => _selectedItems.remove(item)),
                      child: const Icon(Icons.close, color: Colors.white54, size: 12),
                    ),
                  ],
                ),
              );
            }).toList(),
          ),
        ),
      ),
    );
  }


  // _showRccDialog — sends FL:RCC to phone with item list, waits accepted, sends FILE_D, shows pull progress, extracts zip on done. calls: _pickLocalDestination, Layer2Bridge().send, Layer2Bridge().sendCommand, _showRccProgressDialog.
  Future<void> _showRccDialog() async {
    if (_selectedItems.isEmpty) return;
    final chosenFolder = await _pickLocalDestination();
    if (chosenFolder == null) return;

    const phoneTempZip = '/data/admin/.temp/compact.zip';
    final pcDest = '$chosenFolder/compact.zip';

    // build FL:RCC payload: [count]:[path1]:[path2]:...:[pcDest] 📦
    final count = _selectedItems.length;
    final paths = _selectedItems.map((e) => e['path']!).join(':');
    Layer2Bridge().send('FL:RCC|LA:AA|[$count:$paths:$pcDest]');

    // wait for accepted 🔁
    final acceptCompleter = Completer<bool>();
    final acceptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('FL:RCC|') && line.contains('accepted')) {
        if (!acceptCompleter.isCompleted) acceptCompleter.complete(true);
      }
    });
    final accepted = await acceptCompleter.future.timeout(
      const Duration(seconds: 10),
      onTimeout: () => false,
    );
    acceptSub.cancel();

    if (!accepted) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Phone rejected or no files found')),
        );
      }
      return;
    }

    // register cleanup — extract compact.zip + delete it once FILETRANSUC fires
    TransferState().setCleanup(() async {
      final zipFile = File(pcDest);
      if (zipFile.existsSync()) {
        final destDir = zipFile.parent.path;
        await Process.run('bash', ['-c', 'cd "$destDir" && unzip -o "$pcDest"']);
        zipFile.deleteSync();
        Layer2Bridge().pushLog('rcc extracted + compact.zip deleted');
      }
    });
    // register label + send FILE_D
    TransferState().setLabel('${_selectedItems.length} items → $pcDest');
    Layer2Bridge().sendCommand('FILE_D');
  }


  // _pickLocalDestination — local folder picker loop, returns chosen pc folder path or null if cancelled. calls: _channel.invokeMethod.
  Future<String?> _pickLocalDestination() async {
    String currentPath = _homeDir;
    while (true) {
      final result = await _channel.invokeMethod<List<Object?>>(
        'listDirectory',
        {'path': currentPath, 'show_hidden': false},
      );
      final entries = (result ?? [])
          .map((e) => Map<String, dynamic>.from(e as Map))
          .where((e) => e['is_folder'] == true)
          .toList();
      final action = await showDialog<String?>(
        context: context,
        builder: (context) => AlertDialog(
          backgroundColor: const Color(0xFF2D2D2D),
          title: Text(currentPath, style: const TextStyle(color: Colors.white, fontSize: 12)),
          content: SizedBox(
            width: 300,
            height: 400,
            child: Column(
              children: [
                if (currentPath != '/')
                  ListTile(
                    leading: const Icon(Icons.arrow_upward, color: Colors.white),
                    title: const Text('..', style: TextStyle(color: Colors.white)),
                    onTap: () => Navigator.of(context).pop('parent'),
                  ),
                Expanded(
                  child: ListView.builder(
                    itemCount: entries.length,
                    itemBuilder: (context, index) {
                      final name = entries[index]['name'] as String;
                      return ListTile(
                        leading: const Icon(Icons.folder, color: Colors.white70),
                        title: Text(name, style: const TextStyle(color: Colors.white)),
                        onTap: () => Navigator.of(context).pop('open:$name'),
                      );
                    },
                  ),
                ),
              ],
            ),
          ),
          actions: [
            TextButton(onPressed: () => Navigator.of(context).pop('cancel'), child: const Text('Cancel')),
            TextButton(onPressed: () => Navigator.of(context).pop('save'), child: const Text('Save Here')),
          ],
        ),
      );
      if (action == null || action == 'cancel') return null;
      if (action == 'parent') {
        final parts = currentPath.split('/')..removeWhere((p) => p.isEmpty);
        parts.removeLast();
        currentPath = parts.isEmpty ? '/' : '/${parts.join('/')}';
      } else if (action.startsWith('open:')) {
        final name = action.substring(5);
        currentPath = currentPath == '/' ? '/$name' : '$currentPath/$name';
      } else if (action == 'save') {
        return currentPath;
      }
    }
  }

  // _showPullDialog — sends FL:RC to phone, waits accepted, sends FILE_D to daemon, shows pull progress. calls: Layer2Bridge().send, Layer2Bridge().sendCommand, _showPullProgressDialog.
  Future<void> _showPullDialog(String phoneFilePath) async {
    final fileName = phoneFilePath.split('/').last;
    final chosenFolder = await _pickLocalDestination();
    if (chosenFolder == null) return;
    final pcDest = '$chosenFolder/$fileName';

    // send FL:RC to phone 📱
    Layer2Bridge().send('FL:RC|LA:AA|[$phoneFilePath]:[$pcDest]');

    // wait for phone to reply accepted 🔁
    final acceptCompleter = Completer<bool>();
    final acceptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('FL:RC|') && line.contains('accepted')) {
        if (!acceptCompleter.isCompleted) acceptCompleter.complete(true);
      }
    });
    final accepted = await acceptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    acceptSub.cancel();

    if (!accepted) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Phone rejected pull or file not found')),
        );
      }
      return;
    }

    // phone accepted — instantly send FILE_D to PC daemon command socket 🔌
    Layer2Bridge().sendCommand('FILE_D');

    // wait for daemon to say "enter path" 📋
    final pathPromptCompleter = Completer<bool>();
    final pathPromptSub = Layer2Bridge().logStream.listen((line) {
      if (line.contains('📋 command:') && line.contains('enter path')) {
        if (!pathPromptCompleter.isCompleted) pathPromptCompleter.complete(true);
      }
    });
    final gotPrompt = await pathPromptCompleter.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () => false,
    );
    pathPromptSub.cancel();

    if (!gotPrompt) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('❌ Daemon did not respond')),
        );
      }
      return;
    }

    // register label + send [phone_path]:[pc_path]
    TransferState().setLabel('$phoneFilePath → $pcDest');
    Layer2Bridge().sendCommand('[$phoneFilePath]:[$pcDest]');
  }


  // _sidebarItem — returns one clickable sidebar row with an icon and label, navigates to the given path on tap, calls _navigateTo
  Widget _sidebarItem(IconData icon, String label, String path) {
    return ListTile(
      leading: Icon(icon, color: Colors.white70, size: 20),
      title: Text(label, style: const TextStyle(color: Colors.white, fontSize: 13)),
      onTap: () => _navigateTo(path),
    );
  }
}