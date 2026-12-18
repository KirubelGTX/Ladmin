// Entry point and root widget for the wadmin PC-side admin tool. Manages a
// frameless fixed-size window, a Windows registry startup-protection loop
// that runs every 2 seconds, master-password setup/verify/unlock flow using
// a split SHA-512 hash (RAM-half encrypted with AES-256-GCM + disk-half
// across 3 redundant locked files), guard watchdog deployment, WiFi event
// monitoring with auto sniffer start/stop, Layer-2 packet send/receive, and
// the main dashboard with Activity and Startup management navigation.
// lib/main.dart
// PC Admin UI — dark background, island panel, modern minimal design

import 'package:flutter/material.dart';
import 'package:flutter/gestures.dart';
import 'package:provider/provider.dart';
import 'package:window_manager/window_manager.dart';
import 'app_state.dart';
import 'layer2_bridge.dart';

import 'dart:async';
import 'dart:isolate';
import 'dart:io';
import 'dart:math';
import 'dart:convert';
import 'dart:typed_data';
import 'dart:ffi' hide Size;
import 'package:ffi/ffi.dart';
import 'activity_page.dart';
import 'file_receiver_page.dart';
import 'FileManagerPage.dart';
import 'AlertMode.dart';
import 'ActiveWindow.dart';
import 'NotificationPage.dart';
import 'ConnectionsPage.dart';



// Win32 registry API for startup protection
typedef RegCreateKeyExW_C = Int32 Function(
    IntPtr hKey, Pointer<Utf16> lpSubKey, Int32 Reserved, Pointer<Utf16> lpClass,
    Int32 dwOptions, Int32 samDesired, Pointer<Void> lpSecurityAttributes,
    Pointer<IntPtr> phkResult, Pointer<Int32> lpdwDisposition);
typedef RegCreateKeyExW_Dart = int Function(
    int hKey, Pointer<Utf16> lpSubKey, int Reserved, Pointer<Utf16> lpClass,
    int dwOptions, int samDesired, Pointer<Void> lpSecurityAttributes,
    Pointer<IntPtr> phkResult, Pointer<Int32> lpdwDisposition);

typedef RegSetValueExW_C = Int32 Function(
    IntPtr hKey, Pointer<Utf16> lpValueName, Int32 Reserved, Int32 dwType,
    Pointer<Void> lpData, Int32 cbData);
typedef RegSetValueExW_Dart = int Function(
    int hKey, Pointer<Utf16> lpValueName, int Reserved, int dwType,
    Pointer<Void> lpData, int cbData);

typedef RegCloseKey_C = Int32 Function(IntPtr hKey);
typedef RegCloseKey_Dart = int Function(int hKey);

final DynamicLibrary _advapi32 = DynamicLibrary.open('advapi32.dll');
final RegCreateKeyExW_Dart _RegCreateKeyExW = _advapi32.lookupFunction<RegCreateKeyExW_C, RegCreateKeyExW_Dart>('RegCreateKeyExW');
final RegSetValueExW_Dart _RegSetValueExW = _advapi32.lookupFunction<RegSetValueExW_C, RegSetValueExW_Dart>('RegSetValueExW');
final RegCloseKey_Dart _RegCloseKey = _advapi32.lookupFunction<RegCloseKey_C, RegCloseKey_Dart>('RegCloseKey');

const int HKEY_CURRENT_USER = 0x80000001;
const int KEY_SET_VALUE = 0x0002;
const int REG_SZ = 1;
const int REG_BINARY = 3;
const int ERROR_SUCCESS = 0;

// Global startup loop — runs forever, even before unlock
Timer? _startupProtectionTimer;

// function:_fixStartupEntry — writes the wadmin Run key and StartupApproved binary to HKCU to ensure auto-start with Windows. calls: _RegCreateKeyExW, _RegSetValueExW, _RegCloseKey, calloc.free.
void _fixStartupEntry() {
  try {
    final exePath = Platform.resolvedExecutable;
    final exePathNative = exePath.toNativeUtf16();
    final runKeyName = 'wadmin'.toNativeUtf16();
    final subKey1 = 'Software\\Microsoft\\Windows\\CurrentVersion\\Run'.toNativeUtf16();
    final subKey2 = 'Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run'.toNativeUtf16();
    Pointer<IntPtr> phk = calloc<IntPtr>();
    Pointer<Int32> pdw = calloc<Int32>();

    // 1. Write Run key
    int status = _RegCreateKeyExW(HKEY_CURRENT_USER, subKey1, 0, nullptr, 0, KEY_SET_VALUE, nullptr, phk, pdw);
    if (status == ERROR_SUCCESS && phk.value != 0) {
      _RegSetValueExW(phk.value, runKeyName, 0, REG_SZ,
          exePathNative.cast<Void>(), (exePath.length + 1) * 2);
      _RegCloseKey(phk.value);
    }

    // 2. Write StartupApproved binary
    status = _RegCreateKeyExW(HKEY_CURRENT_USER, subKey2, 0, nullptr, 0, KEY_SET_VALUE, nullptr, phk, pdw);
    if (status == ERROR_SUCCESS && phk.value != 0) {
      final enabledState = Uint8List.fromList([
        0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
      ]);
      final ptr = calloc<Uint8>(enabledState.length);
      for (int i = 0; i < enabledState.length; i++) {
        ptr[i] = enabledState[i];
      }
      _RegSetValueExW(phk.value, runKeyName, 0, REG_BINARY,
          ptr.cast<Void>(), enabledState.length);
      calloc.free(ptr);
      _RegCloseKey(phk.value);
    }

    calloc.free(exePathNative);
    calloc.free(runKeyName);
    calloc.free(subKey1);
    calloc.free(subKey2);
    calloc.free(phk);
    calloc.free(pdw);
  } catch (_) {}
}

// function:_startStartupProtectionLoop — runs _fixStartupEntry immediately, then repeats every 2 seconds to protect the registry entries. calls: _fixStartupEntry, Timer.periodic.
void _startStartupProtectionLoop() {
  _fixStartupEntry(); // run immediately
  _startupProtectionTimer = Timer.periodic(const Duration(seconds: 2), (_) {
    _fixStartupEntry(); // repair every 2 seconds
  });
}

// function:main — app entry point; sets up crash logging, starts startup protection, initializes frameless window with fixed 850x600 size, and launches the PCAdminApp. calls: FlutterError.onError, runZonedGuarded, WidgetsFlutterBinding.ensureInitialized, _startStartupProtectionLoop, windowManager.ensureInitialized, windowManager.setAsFrameless, windowManager.setSize, windowManager.center, windowManager.show, runApp.
void main() {
  FlutterError.onError = (details) {
    final error = 'Flutter error: ${details.exception}\n${details.stack}';
    try {
      File('/data/admin/ladmin_crash.log').writeAsStringSync(error, mode: FileMode.append);
    } catch (_) {}
    FlutterError.presentError(details);
  };
  runZonedGuarded(() async {
    // original main body
    WidgetsFlutterBinding.ensureInitialized();
    _startStartupProtectionLoop();
    await windowManager.ensureInitialized();
    await windowManager.setAsFrameless();
    await windowManager.setSize(const Size(1100, 700));
    await windowManager.setMinimumSize(const Size(1100, 700));
    await windowManager.setMaximumSize(const Size(1100, 700));
    await windowManager.center();
    await windowManager.show();
    runApp(const PCAdminApp());
  }, (error, stack) {
    final msg = 'Unhandled error: $error\n$stack';
    try {
      File('/data/admin/ladmin_crash.log').writeAsStringSync(msg, mode: FileMode.append);
    } catch (_) {}
  });
}


// class:PCAdminApp — root StatefulWidget that checks password state on start and navigates to setup, verify, main, or already_running screens. calls: _check.
class PCAdminApp extends StatefulWidget {
  const PCAdminApp({super.key});

  @override
  State<PCAdminApp> createState() => _PCAdminAppState();
}

// class:_PCAdminAppState — manages screen navigation, lifecycle observer for re-locking on resume, and duplicate instance detection with graceful exit.
class _PCAdminAppState extends State<PCAdminApp> with WidgetsBindingObserver {
  String _screen = 'loading'; // 'loading', 'setup', 'verify', 'main', 'already_running'
  bool _maintenanceMode = true; // when true, resume from background will NOT force re-lock

  // function:initState — adds lifecycle observer and triggers initial password state check. calls: WidgetsBinding.instance.addObserver, _check.
  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _check();
  }

  // function:_showAlreadyRunningThenDie — displays a status message for 2 seconds then exits when a duplicate instance is detected. calls: Future.delayed, exit.
  Future<void> _showAlreadyRunningThenDie({
    required ValueChanged<String> onStatusUpdate,
  }) async {
    onStatusUpdate('Another instance is already running...');
    await Future.delayed(const Duration(milliseconds: 2000));
    exit(0);
  }

  // function:dispose — removes lifecycle observer on widget teardown. calls: WidgetsBinding.instance.removeObserver, super.dispose.
  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  // function:didChangeAppLifecycleState — on resume from background, forces re-verification of the master password. calls: setState.
  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.resumed && _screen == 'main' && !_maintenanceMode) {
      // Ask for password again but keep RAM clean as is 🔐
      setState(() => _screen = 'verify');
    }
  }

  // function:_check — asks C++ to open/create the locked password files (C++ owns all filesystem work) and routes to the correct initial screen based on the result. calls: Layer2Bridge().initialize, Layer2Bridge().pmOpenAll, Layer2Bridge().pmIsSet, setState.
  Future<void> _check() async {
    // init bridge first, then let C++ create the admin folder + files itself 🔐
    Layer2Bridge().initialize();
    final openResult = Layer2Bridge().pmOpenAll();

    if (!mounted) return;

    if (openResult == 1) {
      setState(() => _screen = 'already_running');
      return;
    }

    if (!Layer2Bridge().pmIsSet()) {
      // empty or all disagree → setup
      setState(() => _screen = 'setup');
      return;
    }

    setState(() => _screen = 'verify');
  }

  // function:_statusButton — builds a colored on/off status indicator container for a given label and boolean state.
  Widget _statusButton({required String label, required bool isOn}) {
    return Container(
      padding: const EdgeInsets.symmetric(vertical: 10),
      decoration: BoxDecoration(
        color: const Color(0xFF1A1A1A),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(
          color: isOn ? const Color(0xFF0EFF00) : const Color(0xFFDD4646),
          width: 1.5,
        ),
      ),
      child: Row(
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          Container(
            width: 8,
            height: 8,
            decoration: BoxDecoration(
              color: isOn ? const Color(0xFF0EFF00) : const Color(0xFFDD4646),
              shape: BoxShape.circle,
            ),
          ),
          const SizedBox(width: 6),
          Text(
            '$label: ${isOn ? "ON" : "OFF"}',
            style: TextStyle(
              color: isOn ? const Color(0xFF0EFF00) : const Color(0xFFDD4646),
              fontWeight: FontWeight.bold,
              fontSize: 11,
            ),
          ),
        ],
      ),
    );
  }

  // function:build — wraps the app in MultiProvider with PcAppState and renders the current screen based on _screen state. calls: MultiProvider, ChangeNotifierProvider, MaterialApp, _buildScreen.
  @override
  Widget build(BuildContext context) {
    return MultiProvider(
      providers: [
        ChangeNotifierProvider(create: (_) {
          final state = PcAppState();
          state.onWakeRequested = () {
            windowManager.show();
            windowManager.focus();
          };
          return state;
        }),
      ],
      child: MaterialApp(
        title: 'PC Admin',
        debugShowCheckedModeBanner: false,
        builder: (context, child) => Container(
          foregroundDecoration: BoxDecoration(
            border: Border.all(color: Colors.red, width: 2),
            borderRadius: BorderRadius.circular(8),
          ),
          child: child,
        ),
        theme: ThemeData(
          brightness: Brightness.dark,
          scaffoldBackgroundColor: const Color(0xFF111111),
          useMaterial3: true,
        ),
        home: _buildScreen(),
      ),
    );
  }

  // function:_buildScreen — returns the appropriate widget based on the current _screen state (loading/setup/verify/main/already_running). calls: SetupScreen, VerifyScreen, MainScreen, AlreadyRunningScreen constructors.
  Widget _buildScreen() {
    switch (_screen) {
      case 'loading':
        return const Scaffold(body: Center(child: CircularProgressIndicator()));
      case 'setup':
        return SetupScreen(onSet: () => setState(() => _screen = 'main'));
      case 'verify':
        return VerifyScreen(onUnlock: () => setState(() => _screen = 'main'));
      case 'main':
        return const MainScreen();
      case 'already_running':
        return AlreadyRunningScreen(
          onTakeOver: (onStatusUpdate) => _showAlreadyRunningThenDie(onStatusUpdate: onStatusUpdate),
        );
      default:
        return const Scaffold(body: Center(child: CircularProgressIndicator()));
    }
  }
}

// ─── SETUP SCREEN (first launch) ───────────────────────────────────────────────

// class:SetupScreen — first-launch screen where the user creates a master password with confirmation validation.
class SetupScreen extends StatefulWidget {
  final VoidCallback onSet;
  const SetupScreen({super.key, required this.onSet});
  @override State<SetupScreen> createState() => _SetupScreenState();
}

// class:_SetupScreenState — validates password length and match, then persists via PasswordManager and triggers onSet callback. calls: PasswordManager.set.
class _SetupScreenState extends State<SetupScreen> {
  final _ctrl = TextEditingController();
  final _ctrl2 = TextEditingController();
  bool _loading = false;
  String? _error;

  // function:_save — validates both password fields match and are >=4 chars, then persists the password and triggers onSet. calls: PasswordManager.set, widget.onSet.
  Future<void> _save() async {
    if (_ctrl.text.length < 4) {
      setState(() => _error = 'Password too short (min 4)');
      return;
    }
    if (_ctrl.text != _ctrl2.text) {
      setState(() => _error = 'Passwords do not match');
      return;
    }
    setState(() { _loading = true; _error = null; });
    // send password to C++ — it hashes + stores full SHA512 across 3 locked files 🔐
    Layer2Bridge().pmSet(_ctrl.text);
    widget.onSet();
  }

  // function:build — renders the setup UI with password fields, error display, save button, and close button. calls: _save, exit.
  @override
  Widget build(BuildContext context) => Scaffold(
    backgroundColor: const Color(0xFF0A0A0A),
    body: Center(child: Padding(
      padding: const EdgeInsets.all(32),
      child: Column(mainAxisSize: MainAxisSize.min, children: [
        const Icon(Icons.shield_rounded, size: 64, color: Colors.cyanAccent),
        const SizedBox(height: 16),
        const Text('Set Master Password', style: TextStyle(fontSize: 22, fontWeight: FontWeight.bold, color: Colors.white)),
        const SizedBox(height: 8),
        const Text('This protects the admin tool', style: TextStyle(color: Colors.white54)),
        const SizedBox(height: 32),
        TextField(controller: _ctrl, obscureText: true, decoration: const InputDecoration(labelText: 'Password')),
        const SizedBox(height: 12),
        TextField(controller: _ctrl2, obscureText: true, decoration: const InputDecoration(labelText: 'Confirm Password')),
        if (_error != null) ...[
          const SizedBox(height: 8),
          Text(_error!, style: const TextStyle(color: Colors.redAccent)),
        ],
        const SizedBox(height: 24),
        SizedBox(width: double.infinity, child: ElevatedButton(
          style: ElevatedButton.styleFrom(backgroundColor: Colors.cyanAccent, foregroundColor: Colors.black, padding: const EdgeInsets.symmetric(vertical: 14)),
          onPressed: _loading ? null : _save,
          child: _loading ? const CircularProgressIndicator(color: Colors.black) : const Text('Save Password', style: TextStyle(fontWeight: FontWeight.bold)),
        )),
        const SizedBox(height: 12),
        SizedBox(width: double.infinity, child: ElevatedButton(
          style: ElevatedButton.styleFrom(backgroundColor: Colors.redAccent, foregroundColor: Colors.white, padding: const EdgeInsets.symmetric(vertical: 14)),
          onPressed: () => exit(0),
          child: const Text('Close App', style: TextStyle(fontWeight: FontWeight.bold)),
        )),
      ]),
    )),
  );
}

// ─── ALREADY RUNNING SCREEN ─────────────────────────────────────────────────────

// class:AlreadyRunningScreen — shown when another wadmin instance is detected; displays a status message and auto-exits.
class AlreadyRunningScreen extends StatefulWidget {
  final void Function(ValueChanged<String> onStatusUpdate) onTakeOver;
  const AlreadyRunningScreen({super.key, required this.onTakeOver});

  @override
  State<AlreadyRunningScreen> createState() => _AlreadyRunningScreenState();
}

// class:_AlreadyRunningScreenState — triggers the onTakeOver callback after a short delay to show the duplicate-detected message. calls: widget.onTakeOver.
class _AlreadyRunningScreenState extends State<AlreadyRunningScreen> {
  String _status = 'wadmin is already open — resuming...';

  // function:initState — after a 300ms delay, calls onTakeOver with a status updater that rebuilds this widget. calls: Future.delayed, widget.onTakeOver.
  @override
  void initState() {
    super.initState();
    Future.delayed(const Duration(milliseconds: 300), () {
      widget.onTakeOver((status) {
        if (mounted) setState(() => _status = status);
      });
    });
  }

  // function:build — renders a centered progress indicator and the current status text.
  @override
  Widget build(BuildContext context) => Scaffold(
    backgroundColor: const Color(0xFF0A0A0A),
    body: Center(child: Padding(
      padding: const EdgeInsets.all(32),
      child: Column(mainAxisSize: MainAxisSize.min, children: [
        const CircularProgressIndicator(color: Colors.cyanAccent),
        const SizedBox(height: 24),
        Text(
          _status,
          textAlign: TextAlign.center,
          style: const TextStyle(fontSize: 16, fontWeight: FontWeight.bold, color: Colors.white),
        ),
      ]),
    )),
  );
}

// ─── VERIFY SCREEN ──────────────────────────────────────────────────────────────

// class:VerifyScreen — unlock screen that verifies the typed password against the stored hash and saves hotspot credentials on success.
class VerifyScreen extends StatefulWidget {
  final VoidCallback onUnlock;
  const VerifyScreen({super.key, required this.onUnlock});
  @override State<VerifyScreen> createState() => _VerifyScreenState();
}

// class:_VerifyScreenState — sends password to PasswordManager.verify, derives hotspot credentials on match, and triggers onUnlock. calls: PasswordManager.verify, PasswordManager.saveCredentialsFromPassword, widget.onUnlock.
class _VerifyScreenState extends State<VerifyScreen> {
  final _ctrl = TextEditingController();
  bool _loading = false;
  bool _wrong = false;

  // function:_verify — sends password to C++ pm_verify, triggers onUnlock on match or shows error. calls: Layer2Bridge().pmVerify, widget.onUnlock.
  Future<void> _verify() async {
    setState(() { _loading = true; _wrong = false; });
    // C++ does the SHA512 + majority vote check 🔐
    final ok = Layer2Bridge().pmVerify(_ctrl.text);
    if (!mounted) return;
    if (ok) {
      widget.onUnlock();
    } else {
      setState(() { _wrong = true; _loading = false; _ctrl.clear(); });
    }
  }

  // function:build — renders the verify UI with password field, error state, and unlock button. calls: _verify.
  @override
  Widget build(BuildContext context) => Scaffold(
    backgroundColor: const Color(0xFF0A0A0A),
    body: Center(child: Padding(
      padding: const EdgeInsets.all(32),
      child: Column(mainAxisSize: MainAxisSize.min, children: [
        const Icon(Icons.lock_rounded, size: 64, color: Colors.cyanAccent),
        const SizedBox(height: 16),
        const Text('Device Admin', style: TextStyle(fontSize: 24, fontWeight: FontWeight.bold, color: Colors.white)),
        const SizedBox(height: 32),
        TextField(
          controller: _ctrl, obscureText: true,
          decoration: InputDecoration(
            labelText: 'Master Password',
            errorText: _wrong ? 'Wrong password' : null,
          ),
          onSubmitted: (_) => _verify(),
        ),
        const SizedBox(height: 20),
        SizedBox(width: double.infinity, child: ElevatedButton(
          style: ElevatedButton.styleFrom(backgroundColor: Colors.cyanAccent, foregroundColor: Colors.black, padding: const EdgeInsets.symmetric(vertical: 14)),
          onPressed: _loading ? null : _verify,
          child: _loading ? const CircularProgressIndicator(color: Colors.black) : const Text('Unlock', style: TextStyle(fontWeight: FontWeight.bold)),
        )),
      ]),
    )),
  );
}

// class:MainScreen — main post-unlock dashboard with the top island panel (guard indicator, sniffer mode, close-with-hold button) and the Activity/Startup buttons.
class MainScreen extends StatefulWidget {
  const MainScreen({super.key});

  @override
  State<MainScreen> createState() => _MainScreenState();
}

// class:_MainScreenState — manages sniffer mode, heartbeat, WiFi scanning, guard deployment, BLE machine, and the kill-button hold animation. calls: Layer2Bridge methods, _startWifiEventMonitor, _syncListenerToCurrentWifi, windowManager methods, Provider.of<PcAppState>, PasswordManager methods.
class _MainScreenState extends State<MainScreen> with SingleTickerProviderStateMixin {
  final List<String> _receivedMessages = [];
  final TextEditingController _sendController = TextEditingController();
  StreamSubscription<String>? _packetSub;
  StreamSubscription<String>? _logSub;
  bool _layer2Active = false;
  bool _connecting = false;
  String _mode = 'Listening';   // 'Offline' | 'Listening' | 'Connected'
  bool _xHovered = false;

  late AnimationController _killController;
  final PageController _pageController = PageController(viewportFraction: 0.56);
  int _currentPage = 0;

  // function:initState — initializes Layer2Bridge, subscribes to packet and WiFi streams, starts WiFi event monitor, sets up heartbeat timer, and creates the kill-button animation controller. calls: Layer2Bridge().initialize, Layer2Bridge().packetStream.listen, _startWifiEventMonitor, windowManager.show, windowManager.focus, AnimationController constructor.
  @override
  void initState() {
    super.initState();
    Layer2Bridge().initialize();
    _packetSub = Layer2Bridge().logStream.listen((msg) async {
      // wake window if wk signal arrives 🔔
      if (msg.contains('wk')) {
        windowManager.show();
        windowManager.focus();
      }
      // heartbeat reply check only — no log adding here, ActivityPage owns that 🎯
      final cleaned = msg.replaceAll('\x00', '').trim();
      if (cleaned.contains('y')) {
        _heartbeatReplyReceived = true;
        _heartbeatTimer?.cancel();
      }
    });

    _killController = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 4500),
      reverseDuration: const Duration(milliseconds: 1500),
    );
    _killController.addStatusListener((status) {
      if (status == AnimationStatus.completed) {
        Layer2Bridge().pmCloseAll();
        exit(0);
      }
    });
  }

  bool _heartbeatReplyReceived = false;
  Timer? _heartbeatTimer;

  // function:_sendHeartbeatRequest — sends a heartbeat request 'r' over Layer-2 and sets a 5-second timeout waiting for a 'y' reply. calls: Layer2Bridge().send, Timer.
  void _sendHeartbeatRequest() {
    _heartbeatReplyReceived = false;
    final msg = 'r';
    Layer2Bridge().send(msg);
    setState(() {
      _receivedMessages.add('SENT: $msg');
      if (_receivedMessages.length > 50) _receivedMessages.removeAt(0);
    });
    _heartbeatTimer?.cancel();
    _heartbeatTimer = Timer(const Duration(seconds: 5), () {
      if (!_heartbeatReplyReceived) {
        print('PC did not receive heartbeat reply within 5 seconds');
      }
    });
  }

  // function:_toggleMode — no-op, the daemon relay is always on. calls: nothing.
  void _toggleMode() {
    // LocalBlaster runs continuously — no offline mode 🔥
  }



  // function:_testHideAndShowSelf — hides the window for 4 seconds then shows and focuses it again. calls: windowManager.hide, windowManager.show, windowManager.focus.
  void _testHideAndShowSelf() async {
    windowManager.hide();
    for (int i = 4; i >= 1; i--) {
      await Future.delayed(const Duration(seconds: 1));
    }
    windowManager.show();
    windowManager.focus();
  }

  

  // function:_showActivityDialog — shows a dialog with the Layer-2 message log and a send input bar for raw packet transmission. calls: showDialog, Layer2Bridge().packetStream, Layer2Bridge().send.
  void _showActivityDialog(BuildContext parentContext) {
    showDialog(
      context: parentContext,
      builder: (ctx) {
        return StatefulBuilder(
          builder: (context, setDialogState) {
            return AlertDialog(
              backgroundColor: const Color(0xFF1A1A1A),
              title: const Text('Activity Log', style: TextStyle(color: Colors.white)),
              content: SizedBox(
                width: 400, height: 300,
                child: Column(children: [
                  Expanded(
                    child: Container(
                      decoration: BoxDecoration(color: const Color(0xFF0A0A0A), border: Border.all(color: const Color(0xFF3A3A3A)), borderRadius: BorderRadius.circular(4)),
                      padding: const EdgeInsets.all(6),
                      child: _receivedMessages.isEmpty
                          ? const Center(child: Text('No messages yet…', style: TextStyle(color: Colors.grey, fontSize: 11)))
                          : ListView.builder(
                              itemCount: _receivedMessages.length,
                              itemBuilder: (_, i) => Text(_receivedMessages[i], style: const TextStyle(color: Colors.white70, fontFamily: 'monospace', fontSize: 10)),
                            ),
                    ),
                  ),
                  const SizedBox(height: 8),
                  Row(children: [
                    Expanded(
                      child: TextField(
                        controller: _sendController,
                        style: const TextStyle(fontSize: 12, color: Colors.white),
                        decoration: InputDecoration(
                          hintText: 'Type a message…', hintStyle: TextStyle(color: Colors.grey[600], fontSize: 11),
                          contentPadding: const EdgeInsets.symmetric(horizontal: 8),
                          border: OutlineInputBorder(borderRadius: BorderRadius.circular(4), borderSide: const BorderSide(color: Color(0xFF3A3A3A))),
                          enabledBorder: OutlineInputBorder(borderRadius: BorderRadius.circular(4), borderSide: const BorderSide(color: Color(0xFF3A3A3A))),
                          focusedBorder: OutlineInputBorder(borderRadius: BorderRadius.circular(4), borderSide: const BorderSide(color: Color(0xFFDD4646))),
                        ),
                        onSubmitted: (_) { _sendLayer2Message(); setDialogState(() {}); },
                      ),
                    ),
                    const SizedBox(width: 8),
                    ElevatedButton(
                      onPressed: () { _sendLayer2Message(); setDialogState(() {}); },
                      style: ElevatedButton.styleFrom(backgroundColor: const Color(0xFFDD4646), padding: const EdgeInsets.symmetric(horizontal: 12)),
                      child: const Text('Send', style: TextStyle(fontSize: 11)),
                    ),
                  ]),
                ]),
              ),
              actions: [TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('Close'))],
            );
          },
        );
      },
    );
  }

  // function:_sendLayer2Message — sends the current text input as a raw Layer-2 packet and clears the controller. calls: Layer2Bridge().send.
  void _sendLayer2Message() {
    final text = _sendController.text.trim();
    if (text.isEmpty) return;
    final ok = Layer2Bridge().send(text);
    print('Sent "$text" → $ok');
    _sendController.clear();
  }

  

  

  

  

  // function:dispose — cancels packet subscription, disposes text controller and kill animation controller. calls: _packetSub.cancel, _sendController.dispose, _killController.dispose, super.dispose.
  @override
  void dispose() {
    _packetSub?.cancel();
    _logSub?.cancel();
    _sendController.dispose();
    _killController.dispose();
    _pageController.dispose();
    super.dispose();
  }

  // function:build — renders the main UI with the Layer-2 control section (Activity and Startup buttons) and the top-right island panel with guard indicator, mode text, and close-with-hold button. calls: _buildLayer2Section, _buildIslandPanel.
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: const Color(0xFF111111),
      body: Stack(
        children: [
          Center(
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 0, vertical: 60),
              child: _buildLayer2Section(context),
            ),
          ),
          Padding(
            padding: const EdgeInsets.only(top: 16, right: 20),
            child: Align(
              alignment: Alignment.topRight,
              child: Row(
                mainAxisSize: MainAxisSize.min,
                children: [
                  Consumer<PcAppState>(
                    builder: (context, state, _) { return _buildIslandPanel(context, state); },
                  ),
                ],
              ),
            ),
          ),
        ],
      ),
    );
  }

  

  

  // function:_buildIslandPanel — builds the draggable top-right island panel containing the guard indicator, mode text, and close-with-hold button. calls: windowManager.startDragging, _toggleGuards, _toggleMode, _closeButtonWithHold.
  Widget _buildIslandPanel(BuildContext context, PcAppState state) {
    return GestureDetector(
      onPanStart: (_) => windowManager.startDragging(),
      child: MouseRegion(
        cursor: SystemMouseCursors.move,
        child: Container(
          width: 186,
          height: 29,
          decoration: BoxDecoration(color: const Color(0xFF1A1A1A), border: Border.all(color: Colors.red, width: 1), borderRadius: BorderRadius.circular(5)),
          padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 1.5),
          child: Row(
            mainAxisSize: MainAxisSize.max,
            children: [
              Expanded(
                child: GestureDetector(
                  onTap: _toggleMode,
                  child: Text(
                    _mode,
                    style: Theme.of(context).textTheme.bodySmall?.copyWith(
                      color: _mode == 'Connected' ? const Color(0xFF0EFF00) : (_mode == 'Listening' ? Colors.orangeAccent : Colors.grey[500]),
                      fontWeight: FontWeight.w500,
                    ),
                  ),
                ),
              ),
              const SizedBox(width: 8),
              _closeButtonWithHold(),
            ],
          ),
        ),
      ),
    );
  }

  // function:_buildLayer2Section — horizontal-only PageView carousel: full-size center button, neighbors peek ~40px at left/right edges, dots below. calls: _bigButton, Navigator.push.
  Widget _buildLayer2Section(BuildContext context) {
    final pages = <Widget>[
      _bigButton(label: 'Activity', icon: Icons.list_alt, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => ActivityPage(messages: _receivedMessages)))),
      _bigButton(label: 'Files', icon: Icons.folder, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => const FileManagerPage()))),
      _bigButton(label: 'Alert', icon: Icons.campaign, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => const AlertModePage()))),
      _bigButton(label: 'Active Window', icon: Icons.phone_android, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => const ActiveWindowPage()))),
      _bigButton(label: 'Notifications', icon: Icons.notifications, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => const NotificationPage()))),
      _bigButton(label: 'Connections', icon: Icons.cable, onTap: () => Navigator.push(context, MaterialPageRoute(builder: (_) => const ConnectionsPage()))),
    ];
    return Column(
      mainAxisSize: MainAxisSize.min,
      children: [
        SizedBox(
          width: 1000,
          height: 360,
          child: PageView.builder(
            controller: _pageController,
            scrollBehavior: const MaterialScrollBehavior().copyWith(
              dragDevices: {
                PointerDeviceKind.touch,
                PointerDeviceKind.mouse,
                PointerDeviceKind.stylus,
                PointerDeviceKind.trackpad,
              },
            ),
            itemCount: pages.length,
            onPageChanged: (i) => setState(() => _currentPage = i),
            itemBuilder: (context, i) {
              return AnimatedBuilder(
                animation: _pageController,
                builder: (context, child) {
                  double scale = 1.0;
                  if (_pageController.hasClients && _pageController.position.haveDimensions) {
                    final double offset = (_pageController.page! - i).abs();
                    final double dist = offset > 1.0 ? 1.0 : offset;
                    scale = 1.0 - (dist * 0.45);
                  } else {
                    scale = i == 0 ? 1.0 : 0.55;
                  }
                  return Transform.scale(scale: scale, child: child);
                },
                child: Padding(
                  padding: const EdgeInsets.symmetric(horizontal: 100),
                  child: pages[i],
                ),
              );
            },
          ),
        ),
        const SizedBox(height: 12),
        Row(
          mainAxisAlignment: MainAxisAlignment.center,
          children: List.generate(pages.length, (i) {
            final active = i == _currentPage;
            return AnimatedContainer(
              duration: const Duration(milliseconds: 200),
              margin: const EdgeInsets.symmetric(horizontal: 4),
              width: active ? 10 : 8,
              height: active ? 10 : 8,
              decoration: BoxDecoration(
                color: active ? Colors.white : Colors.white30,
                shape: BoxShape.circle,
              ),
            );
          }),
        ),
      ],
    );
  }

  // function:_bigButton — builds a large full-width ElevatedButton with icon and label for dashboard navigation. calls: ElevatedButton.icon constructor.
  Widget _bigButton({required String label, required IconData icon, required VoidCallback onTap}) {
    return ElevatedButton.icon(
      icon: Icon(icon, size: 24, color: Colors.white),
      label: Text(label, style: const TextStyle(fontSize: 15, fontWeight: FontWeight.bold, color: Colors.white)),
      style: ElevatedButton.styleFrom(
        backgroundColor: const Color(0xFF2A2A2A),
        foregroundColor: Colors.white,
        surfaceTintColor: Colors.transparent,
        shadowColor: Colors.transparent,
        elevation: 0,
        shape: RoundedRectangleBorder(
          borderRadius: BorderRadius.circular(12),
          side: const BorderSide(color: Color(0xFF3A3A3A), width: 1.5),
        ),
      ),
      onPressed: onTap,
    );
  }

  // function:_closeButtonWithHold — builds the close button with hold-to-kill animation using _SweepBorderPainter; minimizes on quick click, exits on completed hold if guards are not fired. calls: _killController.forward, _killController.reverse, windowManager.minimize, PasswordManager.deleteRanFile, exit.
  Widget _closeButtonWithHold() {
    return MouseRegion(
      cursor: SystemMouseCursors.click,
      onEnter: (_) => setState(() => _xHovered = true),
      onExit: (_) => setState(() => _xHovered = false),
      child: GestureDetector(
        onTapDown: (_) { _killController.forward(); },
        onTapUp: (_) {
          if (_killController.value == 0.0) { _killController.stop(); _killController.reset(); windowManager.minimize(); }
          else { _killController.reverse(); }
        },
        onTapCancel: () { if (_killController.value > 0.0 && _killController.value < 1.0) { _killController.reverse(); } },
        child: AnimatedBuilder(
          animation: _killController,
          builder: (context, child) {
            return CustomPaint(
              painter: _SweepBorderPainter(progress: _killController.value, color: const Color(0xFFDD4646), strokeWidth: 0.5, radius: 3),
              child: Container(
                width: 28,
                height: 20,
                decoration: BoxDecoration(
                  color: (_xHovered && _killController.value == 0.0) ? Colors.red : Colors.transparent,
                  borderRadius: BorderRadius.circular(3),
                ),
                child: Icon(
                  Icons.close,
                  size: 12,
                  color: (_xHovered && _killController.value == 0.0) ? Colors.white : const Color(0xFFDD4646),
                ),
              ),
            );
          },
        ),
      ),
    );
  }
}

// class:_SweepBorderPainter — CustomPainter that draws a rounded-rectangle border which erases itself clockwise from top-left based on progress (0.0 = full border, 1.0 = fully erased). calls: Canvas.drawPath.
class _SweepBorderPainter extends CustomPainter {
  final double progress;
  final Color color;
  final double strokeWidth;
  final double radius;

  // constructor:_SweepBorderPainter — initializes the painter with progress, color, stroke width, and corner radius.
  _SweepBorderPainter({required this.progress, required this.color, required this.strokeWidth, required this.radius});

  // function:paint — draws the erasing border on the canvas by computing the visible portion of the rounded rectangle path based on progress. calls: Path.addRRect, path.computeMetrics, metric.extractPath, canvas.drawPath.
  @override
  void paint(Canvas canvas, Size size) {
    final rect = Rect.fromLTWH(strokeWidth / 2, strokeWidth / 2, size.width - strokeWidth, size.height - strokeWidth);
    final rrect = RRect.fromRectAndRadius(rect, Radius.circular(radius));
    final fullPath = Path()..addRRect(rrect);
    final metrics = fullPath.computeMetrics().toList();
    if (metrics.isEmpty) return;
    final metric = metrics.first;
    final totalLength = metric.length;
    final visibleLength = totalLength * progress;
    if (visibleLength <= 0) return;
    final visiblePath = metric.extractPath(0, visibleLength);
    final paint = Paint()..color = color..style = PaintingStyle.stroke..strokeWidth = strokeWidth;
    canvas.drawPath(visiblePath, paint);
  }

  // function:shouldRepaint — returns true if the progress value changed, triggering a repaint.
  @override
  bool shouldRepaint(covariant _SweepBorderPainter oldDelegate) { return oldDelegate.progress != progress; }
}