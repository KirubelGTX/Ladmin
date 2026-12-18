// Dart FFI bridge to the native C++ layer2_engine/wifi_controller/BluetoothManager
// compiled into the Ladmin runner executable. Exposes WiFi sniffer start/stop, raw
// packet send/receive, Bluetooth radio control and BLE scan, and WiFi
// enable/disable/connect/disconnect. Uses Dart native ports registered with
// C++ for zero-polling event delivery from native WiFi/Bluetooth/packet
// callbacks directly into Dart broadcast streams.
import 'dart:ffi';
import 'dart:async';
import 'dart:io';
import 'dart:isolate';
import 'dart:typed_data';
import 'package:ffi/ffi.dart';

// FFI typedefs for all C++ exported functions
typedef SendPacketC = Int8 Function(Pointer<Utf8>);
typedef SendPacketDart = int Function(Pointer<Utf8>);
typedef SendCommandC = Int8 Function(Pointer<Utf8>);
typedef SendCommandDart = int Function(Pointer<Utf8>);
typedef EnableWifiC = Int8 Function();
typedef EnableWifiDart = int Function();
typedef DisconnectWifiC = Int8 Function();
typedef DisconnectWifiDart = int Function();

typedef GetWifiStatusC = Int32 Function();
typedef GetWifiStatusDart = int Function();
typedef GetWifiConnectedC = Int32 Function();
typedef GetWifiConnectedDart = int Function();
typedef ToggleWifiC = Void Function();
typedef ToggleWifiDart = void Function();
typedef IsAdminConnectedC = Int8 Function();
typedef IsAdminConnectedDart = int Function();
typedef InitDartApiDLC = IntPtr Function(Pointer<Void>);
typedef InitDartApiDLDart = int Function(Pointer<Void>);
typedef BmRegisterPortC = Void Function(Int64);
typedef BmRegisterPortDart = void Function(int);
typedef RegisterWifiPortC = Void Function(Int64);
typedef RegisterWifiPortDart = void Function(int);
typedef ActiveWindowRegisterPortC = Void Function(Int64);
typedef ActiveWindowRegisterPortDart = void Function(int);
typedef ActiveWindowRegisterIconPortC = Void Function(Int64);
typedef ActiveWindowRegisterIconPortDart = void Function(int);
typedef GetPhoneActiveWindowC = Pointer<Utf8> Function();
typedef GetPhoneActiveWindowDart = Pointer<Utf8> Function();
typedef NotificationRegisterPortC = Void Function(Int64);
typedef NotificationRegisterPortDart = void Function(int);
typedef GetNotificationCountC = Int32 Function();
typedef GetNotificationCountDart = int Function();
typedef GetNotificationEntryC = Int32 Function(Int32, Pointer<Utf8>, Int32);
typedef GetNotificationEntryDart = int Function(int, Pointer<Utf8>, int);
typedef ClearAllNotificationsC = Int8 Function();
typedef ClearAllNotificationsDart = int Function();
typedef NotificationPostC = Void Function(Pointer<Utf8>);
typedef NotificationPostDart = void Function(Pointer<Utf8>);


// wifi_controller.cc FFI typedef 🟢
typedef WifiCheckAndConnectC = Void Function();
typedef WifiCheckAndConnectDart = void Function();
typedef ReloadAndConnectC = Void Function();
typedef ReloadAndConnectDart = void Function();
typedef RegisterReloadPortC = Void Function(Int64);
typedef RegisterReloadPortDart = void Function(int);

// Loader.cc FFI typedef 🔌
typedef KillLocalBlasterC = Int8 Function();
typedef KillLocalBlasterDart = int Function();


// logs.cc FFI typedefs 🗂️
typedef PushLogC = Void Function(Pointer<Utf8>);
typedef PushLogDart = void Function(Pointer<Utf8>);
typedef GetLogCountC = Int32 Function();
typedef GetLogCountDart = int Function();
typedef GetLogEntryC = Int32 Function(Int32, Pointer<Utf8>, Int32);
typedef GetLogEntryDart = int Function(int, Pointer<Utf8>, int);
typedef ClearLogsC = Void Function();
typedef ClearLogsDart = void Function();
typedef RegisterLogPortC = Void Function(Int64);
typedef RegisterLogPortDart = void Function(int);

// password_manager.cc FFI typedefs 🔐
typedef PmOpenAllC = Int32 Function();
typedef PmOpenAllDart = int Function();
typedef PmCloseAllC = Void Function();
typedef PmCloseAllDart = void Function();
typedef PmIsAnotherInstanceC = Int32 Function();
typedef PmIsAnotherInstanceDart = int Function();
typedef PmIsSetC = Int32 Function();
typedef PmIsSetDart = int Function();
typedef PmSetC = Int32 Function(Pointer<Utf8>);
typedef PmSetDart = int Function(Pointer<Utf8>);
typedef PmVerifyC = Int32 Function(Pointer<Utf8>);
typedef PmVerifyDart = int Function(Pointer<Utf8>);
typedef PmGetFullHashC = Int32 Function(Pointer<Utf8>, Int32);
typedef PmGetFullHashDart = int Function(Pointer<Utf8>, int);

// class:Layer2Bridge — singleton FFI bridge that looks up all C++ functions from the process, initializes Dart native ports, and exposes WiFi/Bluetooth/BLE/packet operations to Dart. calls: DynamicLibrary.process, lookupFunction, _initDartApiDL, _registerBluetoothPort, _registerPacketPort, _registerWifiPort, RawReceivePort constructor.
class Layer2Bridge {
  static final Layer2Bridge _instance = Layer2Bridge._();
  // function:Layer2Bridge — factory constructor returning the single shared instance.
  factory Layer2Bridge() => _instance;
  // function:Layer2Bridge._ — private constructor for singleton pattern.
  Layer2Bridge._();

  late final DynamicLibrary _lib;
  
  late final SendPacketDart _sendPacket;
  late final SendCommandDart _sendCommand;
  
  late final EnableWifiDart _enableWifi;
  late final DisconnectWifiDart _disconnectWifi;
  late final EnableWifiDart _disableWifi;
  late final GetWifiStatusDart _getWifiStatus;
  late final GetWifiConnectedDart _getWifiConnected;
  late final ToggleWifiDart _toggleWifi;
  late final IsAdminConnectedDart _isAdminConnected;
  late final InitDartApiDLDart _initDartApiDL;

  
  late final RegisterWifiPortDart _registerWifiPort;
  late final ActiveWindowRegisterPortDart _registerActiveWindowPort;
  late final ActiveWindowRegisterIconPortDart _registerActiveWindowIconPort;
  late final GetPhoneActiveWindowDart _getPhoneActiveWindow;
  late final NotificationRegisterPortDart _registerNotificationPort;
  late final GetNotificationCountDart _getNotificationCount;
  late final GetNotificationEntryDart _getNotificationEntry;
  late final ClearAllNotificationsDart _clearAllNotifications;
  late final NotificationPostDart _notificationPost;


  // wifi_controller.cc FFI field 🟢
  late final WifiCheckAndConnectDart _wifiCheckAndConnect;
  late final ReloadAndConnectDart _reloadAndConnect;
  late final RegisterReloadPortDart _registerReloadPort;

  // Loader.cc FFI field 🔌
  late final KillLocalBlasterDart _killLocalBlaster;


  // logs.cc FFI fields 🗂️
  late final PushLogDart _pushLog;
  late final GetLogCountDart _getLogCount;
  late final GetLogEntryDart _getLogEntry;
  late final ClearLogsDart _clearLogs;
  late final RegisterLogPortDart _registerLogPort;

  // password_manager.cc FFI fields 🔐
  late final PmOpenAllDart _pmOpenAll;
  late final PmCloseAllDart _pmCloseAll;
  late final PmIsAnotherInstanceDart _pmIsAnotherInstance;
  late final PmIsSetDart _pmIsSet;
  late final PmSetDart _pmSet;
  late final PmVerifyDart _pmVerify;
  late final PmGetFullHashDart _pmGetFullHash;

  



  final StreamController<String> _wifiController = StreamController<String>.broadcast();
  // get:wifiStream — broadcast stream of WiFi power and connection events.
  Stream<String> get wifiStream => _wifiController.stream;

  final StreamController<String> _logController = StreamController<String>.broadcast();
  // get:logStream — broadcast stream of every push_log call from C++ fired live into Dart 🔥
  Stream<String> get logStream => _logController.stream;

  final StreamController<String> _reloadController = StreamController<String>.broadcast();
  // get:reloadStream — broadcast stream that fires RELOAD_OK/RELOAD_FAIL from reload_and_connect 🔄
  Stream<String> get reloadStream => _reloadController.stream;

  final StreamController<String> _activeWindowController = StreamController<String>.broadcast();
  // get:activeWindowStream — broadcast stream of the phone's currently active app, live 📱
  Stream<String> get activeWindowStream => _activeWindowController.stream;

  final StreamController<Uint8List?> _activeWindowIconController = StreamController<Uint8List?>.broadcast();
  // get:activeWindowIconStream — broadcast stream of the phone's current app icon PNG bytes, or null to show default 🖼️
  Stream<Uint8List?> get activeWindowIconStream => _activeWindowIconController.stream;

  final StreamController<String> _notificationController = StreamController<String>.broadcast();
  // get:notificationStream — broadcast stream of new notifications as "pkg|content|timestamp|hasImage", live 🔔
  Stream<String> get notificationStream => _notificationController.stream;



  RawReceivePort? _wifiPort;
  
  RawReceivePort? _logPort;
  RawReceivePort? _reloadPort;
  RawReceivePort? _activeWindowPort;
  RawReceivePort? _activeWindowIconPort;
  RawReceivePort? _notificationPort;

  bool _initialized = false;

  // function:initialize — looks up all C++ functions from the process, initializes the Dart API DL, creates RawReceivePorts for Bluetooth/WiFi/packet events, and registers them with C++. calls: DynamicLibrary.process, lookupFunction, _initDartApiDL, NativeApi.initializeApiDLData, RawReceivePort constructor, _bmRegisterPort, _registerPacketPort, _registerWifiPort.
  void initialize() {
    if (_initialized) return;
    _lib = DynamicLibrary.process();
    
    _sendPacket = _lib.lookupFunction<SendPacketC, SendPacketDart>('send_packet');
    _sendCommand = _lib.lookupFunction<SendCommandC, SendCommandDart>('send_command');
    
    _enableWifi = _lib.lookupFunction<EnableWifiC, EnableWifiDart>('enable_wifi');
    _disconnectWifi = _lib.lookupFunction<DisconnectWifiC, DisconnectWifiDart>('disconnect_wifi');
    _disableWifi = _lib.lookupFunction<EnableWifiC, EnableWifiDart>('disable_wifi');

    _getWifiStatus = _lib.lookupFunction<GetWifiStatusC, GetWifiStatusDart>('get_wifi_status');
    _getWifiConnected = _lib.lookupFunction<GetWifiConnectedC, GetWifiConnectedDart>('get_wifi_connected');
    _toggleWifi = _lib.lookupFunction<ToggleWifiC, ToggleWifiDart>('toggle_wifi');
    _isAdminConnected = _lib.lookupFunction<IsAdminConnectedC, IsAdminConnectedDart>('is_admin_connected');
    _initDartApiDL = _lib.lookupFunction<InitDartApiDLC, InitDartApiDLDart>('InitDartApiDL');

    
    _registerWifiPort = _lib.lookupFunction<RegisterWifiPortC, RegisterWifiPortDart>('register_wifi_port');
    _registerActiveWindowPort = _lib.lookupFunction<ActiveWindowRegisterPortC, ActiveWindowRegisterPortDart>('active_window_register_port');
    _registerActiveWindowIconPort = _lib.lookupFunction<ActiveWindowRegisterIconPortC, ActiveWindowRegisterIconPortDart>('active_window_register_icon_port');
    _getPhoneActiveWindow = _lib.lookupFunction<GetPhoneActiveWindowC, GetPhoneActiveWindowDart>('get_phone_active_window');
    _registerNotificationPort = _lib.lookupFunction<NotificationRegisterPortC, NotificationRegisterPortDart>('notification_register_port');
    _getNotificationCount = _lib.lookupFunction<GetNotificationCountC, GetNotificationCountDart>('get_notification_count');
    _getNotificationEntry = _lib.lookupFunction<GetNotificationEntryC, GetNotificationEntryDart>('get_notification_entry');
    _clearAllNotifications = _lib.lookupFunction<ClearAllNotificationsC, ClearAllNotificationsDart>('clear_all_notifications');
    _notificationPost = _lib.lookupFunction<NotificationPostC, NotificationPostDart>('notification_post');


    // wifi_controller.cc lookup 🟢
    _wifiCheckAndConnect = _lib.lookupFunction<WifiCheckAndConnectC, WifiCheckAndConnectDart>('wifi_check_and_connect');
    _reloadAndConnect = _lib.lookupFunction<ReloadAndConnectC, ReloadAndConnectDart>('reload_and_connect');
    _registerReloadPort = _lib.lookupFunction<RegisterReloadPortC, RegisterReloadPortDart>('register_reload_port');

    // Loader.cc lookup 🔌
    _killLocalBlaster = _lib.lookupFunction<KillLocalBlasterC, KillLocalBlasterDart>('kill_localblaster');


    // logs.cc lookups 🗂️
    _pushLog = _lib.lookupFunction<PushLogC, PushLogDart>('push_log');
    _getLogCount = _lib.lookupFunction<GetLogCountC, GetLogCountDart>('get_log_count');
    _getLogEntry = _lib.lookupFunction<GetLogEntryC, GetLogEntryDart>('get_log_entry');
    _clearLogs = _lib.lookupFunction<ClearLogsC, ClearLogsDart>('clear_logs');
    _registerLogPort = _lib.lookupFunction<RegisterLogPortC, RegisterLogPortDart>('register_log_port');

    // password_manager.cc lookups 🔐
    _pmOpenAll = _lib.lookupFunction<PmOpenAllC, PmOpenAllDart>('open_all_locked_files');
    _pmCloseAll = _lib.lookupFunction<PmCloseAllC, PmCloseAllDart>('close_all_locked_files');
    _pmIsAnotherInstance = _lib.lookupFunction<PmIsAnotherInstanceC, PmIsAnotherInstanceDart>('pm_is_another_instance');
    _pmIsSet = _lib.lookupFunction<PmIsSetC, PmIsSetDart>('pm_is_set');
    _pmSet = _lib.lookupFunction<PmSetC, PmSetDart>('pm_set');
    _pmVerify = _lib.lookupFunction<PmVerifyC, PmVerifyDart>('pm_verify');
    _pmGetFullHash = _lib.lookupFunction<PmGetFullHashC, PmGetFullHashDart>('pm_get_full_hash');
    _initDartApiDL(NativeApi.initializeApiDLData);
    _initialized = true;

    



    _wifiPort = RawReceivePort((dynamic msg) {
      if (msg is String && msg.isNotEmpty) _wifiController.add(msg);
    });
    _registerWifiPort(_wifiPort!.sendPort.nativePort);

    _logPort = RawReceivePort((dynamic msg) {
      if (msg is String && msg.isNotEmpty) _logController.add(msg);
    });
    _registerLogPort(_logPort!.sendPort.nativePort);

    _reloadPort = RawReceivePort((dynamic msg) {
      if (msg is String && msg.isNotEmpty) _reloadController.add(msg);
    });
    _registerReloadPort(_reloadPort!.sendPort.nativePort);

    _activeWindowPort = RawReceivePort((dynamic msg) {
      if (msg is String && msg.isNotEmpty) _activeWindowController.add(msg);
    });
    _registerActiveWindowPort(_activeWindowPort!.sendPort.nativePort);

    _activeWindowIconPort = RawReceivePort((dynamic msg) {
      if (msg == null) {
        _activeWindowIconController.add(null);
      } else if (msg is Uint8List && msg.isNotEmpty) {
        _activeWindowIconController.add(msg);
      }
    });
    _registerActiveWindowIconPort(_activeWindowIconPort!.sendPort.nativePort);

    _notificationPort = RawReceivePort((dynamic msg) {
      if (msg is String && msg.isNotEmpty) _notificationController.add(msg);
    });
    _registerNotificationPort(_notificationPort!.sendPort.nativePort);


  }

  

  // function:enableWifi — turns the WiFi radio on via NetworkManager. calls: _enableWifi.
  bool enableWifi() { if (!_initialized) return false; return _enableWifi() != 0; }

  // function:disconnectWifi — disconnects from the currently connected WiFi network. calls: _disconnectWifi.
  bool disconnectWifi() { if (!_initialized) return false; return _disconnectWifi() != 0; }

  // function:disableWifi — turns the WiFi radio off via NetworkManager. calls: _disableWifi.
  bool disableWifi() { if (!_initialized) return false; return _disableWifi() != 0; }

  

  // function:send — sends a raw Layer-2 packet with the given message string via the native send_packet function. calls: _sendPacket, calloc.free.
  bool send(String message) {
    if (!_initialized) return false;
    final msgPtr = message.toNativeUtf8();
    final result = _sendPacket(msgPtr);
    calloc.free(msgPtr);
    return result != 0;
  }

  // function:sendCommand — sends a raw string via the command socket instead of the message socket. calls: _sendCommand, calloc.free.
  bool sendCommand(String message) {
    if (!_initialized) return false;
    final msgPtr = message.toNativeUtf8();
    final result = _sendCommand(msgPtr);
    calloc.free(msgPtr);
    return result != 0;
  }



  // function:getWifiStatus — returns the current WiFi radio power state from native. calls: _getWifiStatus.
  int getWifiStatus() { if (!_initialized) return -1; return _getWifiStatus(); }

  // function:getWifiConnected — returns whether WiFi is currently connected to any SSID. calls: _getWifiConnected.
  int getWifiConnected() { if (!_initialized) return -1; return _getWifiConnected(); }

  // function:toggleWifi — flips wifi radio on/off via native toggle_wifi. calls: _toggleWifi.
  void toggleWifi() { if (!_initialized) return; _toggleWifi(); }

  // function:isAdminConnected — checks native admin-connected flag before starting screamer. calls: _isAdminConnected.
  bool isAdminConnected() { if (!_initialized) return false; return _isAdminConnected() != 0; }



  // function:wifiCheckAndConnect — triggers C++ WiFi check/scan/connect logic. calls: _wifiCheckAndConnect.
  void wifiCheckAndConnect() { if (!_initialized) return; _wifiCheckAndConnect(); }

  // function:reloadAndConnect — triggers C++ scan/pick/construct/connect logic for the reload button. calls: _reloadAndConnect.
  void reloadAndConnect() { if (!_initialized) return; _reloadAndConnect(); }


  // function:killLocalBlaster — kills LocalBlaster via killall -9; supervisor redeploys automatically. calls: _killLocalBlaster.
  bool killLocalBlaster() { if (!_initialized) return false; return _killLocalBlaster() != 0; }


  // function:pushLog — pushes a log entry to the C++ ring buffer. calls: _pushLog.
  void pushLog(String entry) {
    if (!_initialized) return;
    final ptr = entry.toNativeUtf8();
    _pushLog(ptr);
    calloc.free(ptr);
  }

  // function:getLogCount — returns current number of log entries in C++ buffer. calls: _getLogCount.
  int getLogCount() { if (!_initialized) return 0; return _getLogCount(); }

  // function:getLogEntry — returns log entry at given index from C++ buffer, or null if out of range. calls: _getLogEntry.
  String? getLogEntry(int index) {
    if (!_initialized) return null;
    final buf = calloc<Uint8>(512).cast<Utf8>();
    final result = _getLogEntry(index, buf, 512);
    String? entry;
    if (result == 1) {
      try {
        entry = buf.toDartString();
      } catch (_) {
        entry = '[unreadable log]';
      }
    }
    calloc.free(buf);
    return entry;
  }

  // function:clearLogs — clears all log entries from C++ buffer. calls: _clearLogs.
  void clearLogs() { if (!_initialized) return; _clearLogs(); }

  // function:getAllLogs — returns all logs from C++ buffer as a list. calls: getLogCount, getLogEntry.
  List<String> getAllLogs() {
    final count = getLogCount();
    final logs = <String>[];
    for (int i = 0; i < count; i++) {
      final entry = getLogEntry(i);
      if (entry != null) logs.add(entry);
    }
    return logs;
  }

  // function:pmOpenAll — opens all 3 locked password files. returns 0=ok, 1=another instance, -1=error. calls: _pmOpenAll.
  int pmOpenAll() { if (!_initialized) return -1; return _pmOpenAll(); }

  // function:pmCloseAll — closes all 3 locked password files. calls: _pmCloseAll.
  void pmCloseAll() { if (!_initialized) return; _pmCloseAll(); }

  // function:pmIsAnotherInstance — returns true if another Ladmin instance owns the locked files. calls: _pmIsAnotherInstance.
  bool pmIsAnotherInstance() { if (!_initialized) return false; return _pmIsAnotherInstance() == 1; }

  // function:pmIsSet — returns true if password has been set on disk. calls: _pmIsSet.
  bool pmIsSet() { if (!_initialized) return false; return _pmIsSet() == 1; }

  // function:pmSet — hashes and stores password across 3 locked files. calls: _pmSet.
  bool pmSet(String password) {
    if (!_initialized) return false;
    final ptr = password.toNativeUtf8();
    final result = _pmSet(ptr);
    calloc.free(ptr);
    return result == 1;
  }

  // function:pmVerify — verifies password against majority of 3 locked files. calls: _pmVerify.
  bool pmVerify(String password) {
    if (!_initialized) return false;
    final ptr = password.toNativeUtf8();
    final result = _pmVerify(ptr);
    calloc.free(ptr);
    return result == 1;
  }

  // function:getPhoneActiveWindow — pulls the current phone active window value directly from C++. calls: _getPhoneActiveWindow.
  String getPhoneActiveWindow() { if (!_initialized) return 'no data'; return _getPhoneActiveWindow().toDartString(); }

  // function:getNotificationCount — returns how many notifications are archived on disk. calls: _getNotificationCount.
  int getNotificationCount() { if (!_initialized) return 0; return _getNotificationCount(); }

  // function:getNotificationEntry — returns notification entry at index as "pkg|content|timestamp|hasImage", or null if out of range. calls: _getNotificationEntry.
  String? getNotificationEntry(int index) {
    if (!_initialized) return null;
    final buf = calloc<Uint8>(1024).cast<Utf8>();
    final result = _getNotificationEntry(index, buf, 1024);
    String? entry;
    if (result == 1) {
      try {
        entry = buf.toDartString();
      } catch (_) {
        entry = null;
      }
    }
    calloc.free(buf);
    return entry;
  }

  // function:getAllNotifications — returns up to 200 newest archived notifications from C++ as a list. calls: getNotificationCount, getNotificationEntry.
  List<String> getAllNotifications() {
    final count = getNotificationCount();
    final cap = count > 200 ? 200 : count;
    final list = <String>[];
    for (int i = 0; i < cap; i++) {
      final entry = getNotificationEntry(i);
      if (entry != null) list.add(entry);
    }
    return list;
  }

  // function:clearAllNotifications — deletes every archived notification off disk via native clear_all_notifications. calls: _clearAllNotifications.
  bool clearAllNotifications() { if (!_initialized) return false; return _clearAllNotifications() != 0; }

  // function:notificationPost — triggers a desktop toast via native Notification::post. calls: _notificationPost, calloc.free.
  void notificationPost(String message) {
    if (!_initialized) return;
    final ptr = message.toNativeUtf8();
    _notificationPost(ptr);
    calloc.free(ptr);
  }

  // function:pmGetFullHash — reads majority-trusted full SHA-512 hash from disk. returns null on failure. calls: _pmGetFullHash.
  String? pmGetFullHash() {
    if (!_initialized) return null;
    final buf = calloc<Uint8>(129).cast<Utf8>();
    final result = _pmGetFullHash(buf, 129);
    String? hash;
    if (result == 1) {
      try {
        hash = buf.toDartString();
      } catch (_) {
        hash = null;
      }
    }
    calloc.free(buf);
    return hash;
  }

  // function:dispose — closes all RawReceivePorts and stream controllers, and stops the Bluetooth monitor. calls: _bluetoothPort.close, _wifiPort.close, _logPort.close, _bluetoothController.close, _wifiController.close, _logController.close, stopBluetoothMonitor.
  void dispose() {
    _wifiPort?.close();
    _logPort?.close();
    _reloadPort?.close();

    _wifiController.close();
    _logController.close();
    _reloadController.close();

  }
}