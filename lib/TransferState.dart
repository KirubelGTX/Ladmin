// lib/transferState.dart
// Global transfer state singleton for Ladmin. Survives FileManagerPage close
// and reopen, so the transfer card always appears when the page opens during
// a running transfer. Listens to Layer2Bridge().logStream once and drives one
// bottom card (progress, Pause, Cancel, Done) for every transfer — phone-started
// or PC-started. Cleanup callbacks (delete compact.zip, extract rcc zip) are
// registered per-transfer via setCleanup() and fire once on done.
import 'dart:async';
import 'layer2_bridge.dart';

class TransferSnapshot {
  final bool isActive;
  final bool isDone;
  final bool isRed;
  final int current;
  final int total;
  final String statusLine;
  final String label;

  const TransferSnapshot({
    required this.isActive,
    required this.isDone,
    required this.isRed,
    required this.current,
    required this.total,
    required this.statusLine,
    required this.label,
  });
}

class TransferState {
  static final TransferState _inst = TransferState._();
  factory TransferState() => _inst;
  TransferState._();

  final StreamController<TransferSnapshot> _controller =
      StreamController<TransferSnapshot>.broadcast();
  Stream<TransferSnapshot> get stream => _controller.stream;

  bool _isActive = false;
  bool _isDone = false;
  bool _isRed = false;
  int _current = 0;
  int _total = 0;
  String _statusLine = '';
  String _label = '';

  void Function()? _cleanup;
  StreamSubscription<String>? _logSub;
  Timer? _redTimer;
  Timer? _dismissTimer;
  bool _initialized = false;

  TransferSnapshot get snapshot => TransferSnapshot(
        isActive: _isActive,
        isDone: _isDone,
        isRed: _isRed,
        current: _current,
        total: _total,
        statusLine: _statusLine,
        label: _label,
      );

  void ensureInit() {
    if (_initialized) return;
    _initialized = true;
    Layer2Bridge().initialize();
    _logSub = Layer2Bridge().logStream.listen(_onLine);
  }

  void setCleanup(void Function()? callback) {
    _cleanup = callback;
  }

  void setLabel(String label) {
    _label = label;
    _emit();
  }

  String _parseAcceptedLabel(String line) {
    if (line.contains('FL:SNA accepted')) {
      final i = line.indexOf('phoneSrc=');
      if (i == -1) return '';
      final rest = line.substring(i + 9);
      final sp = rest.indexOf(' pcDst=');
      if (sp == -1) return '';
      return '${rest.substring(0, sp)} → ${rest.substring(sp + 8)}';
    }
    if (line.contains('FL:SNCA accepted')) {
      final i = line.indexOf('payload=');
      if (i == -1) return '';
      final parts = line.substring(i + 8).split(':');
      if (parts.length < 2) return '';
      return '${parts[0]} items → ${parts.last}/compact.zip';
    }
    if (line.contains('FL:RCA accepted')) {
      final i = line.indexOf('pcSrc=');
      if (i == -1) return '';
      final rest = line.substring(i + 6);
      final sp = rest.indexOf(' phoneDst=');
      if (sp == -1) return '';
      return '${rest.substring(0, sp)} → ${rest.substring(sp + 10)}';
    }
    if (line.contains('FL:RCCA accepted')) {
      final i = line.indexOf('zipped ');
      final j = line.indexOf(' items → phoneDst=');
      if (i == -1 || j == -1) return '';
      return '${line.substring(i + 7, j)} items → ${line.substring(j + 19)}';
    }
    return '';
  }

  void _onLine(String line) {
    // grab transfer label from accepted lines (SNA / SNCA / RCA / RCCA)
    if (_label.isEmpty) {
      final parsed = _parseAcceptedLabel(line);
      if (parsed.isNotEmpty) {
        _label = parsed;
        _emit();
      }
    }

    if (line.contains('PROGRESS:')) {
      final m = RegExp(r'PROGRESS:(\d+)/(\d+)').firstMatch(line);
      if (m != null) {
        _current = int.parse(m.group(1)!);
        _total = int.parse(m.group(2)!);
        if (!_isActive) {
          _isActive = true;
          _isDone = false;
          _isRed = false;
          _statusLine = '';
          _dismissTimer?.cancel();
        }
        _emit();
      }
      return;
    }

    if (line.contains('file recieving...') && !_isActive) {
      _isActive = true;
      _isDone = false;
      _isRed = false;
      _current = 0;
      _total = 0;
      _statusLine = '';
      _dismissTimer?.cancel();
      _emit();
      return;
    }

    if (_isActive &&
        !_isDone &&
        (line.contains('FILETRANSUC') ||
            (line.contains('📋 command:') && line.contains('file sent')) ||
            (line.contains('📋 command:') && line.contains('file recieved')) ||
            line.contains('transfer aborted'))) {
      _isDone = true;
      _emit();
      try {
        _cleanup?.call();
      } catch (_) {}
      _cleanup = null;
    }
  }

  Future<void> pause() async {
    if (_statusLine == 'Pausing...') return;
    _isRed = false;
    _statusLine = 'Pausing...';
    _emit();

    final completer = Completer<String?>();
    StreamSubscription<String>? sub;
    sub = Layer2Bridge().logStream.listen((line) {
      if (completer.isCompleted) return;
      final trimmed = line.replaceAll('\x00', '').trim();
      if (trimmed.contains('RESUMED')) {
        completer.complete('RESUMED');
      } else if (trimmed.contains('ER01')) {
        completer.complete('ER01');
      }
    });

    Layer2Bridge().sendCommand('RESUME');

    final result = await completer.future.timeout(
      const Duration(seconds: 3),
      onTimeout: () => null,
    );
    try {
      await sub.cancel();
    } catch (_) {}

    if (result == 'RESUMED') {
      _statusLine = 'Resumed';
      _emit();
      _dismissTimer?.cancel();
      _dismissTimer = Timer(const Duration(seconds: 1), _reset);
    } else {
      _isRed = true;
      _statusLine = '';
      _emit();
      _redTimer?.cancel();
      _redTimer = Timer(const Duration(seconds: 2), () {
        _isRed = false;
        _emit();
      });
    }
  }

  void dismiss() {
    _reset();
  }

  void _reset() {
    _isActive = false;
    _isDone = false;
    _isRed = false;
    _current = 0;
    _total = 0;
    _statusLine = '';
    _label = '';
    _cleanup = null;
    _redTimer?.cancel();
    _redTimer = null;
    _dismissTimer?.cancel();
    _dismissTimer = null;
    _emit();
  }

  void _emit() {
    if (!_controller.isClosed) _controller.add(snapshot);
  }
}