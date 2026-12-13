// Central state management for the Ladmin PC-side admin tool using
// ChangeNotifier/Provider. Guard watchdog system removed entirely — Ladmin
// has no Guard A/B processes. Tracks log entries and UI busy/ready state.
// lib/app_state.dart
import 'package:flutter/material.dart';
import 'layer2_bridge.dart';

// class:PcAppState — ChangeNotifier that tracks UI busy/ready state and log entries. calls: Layer2Bridge().pmCloseAll.
class PcAppState extends ChangeNotifier {

  VoidCallback? onWakeRequested;
  List<String> _logs = [];

  // function:shutdownCleanup — closes all native locked password files before app exit. calls: Layer2Bridge().pmCloseAll.
  void shutdownCleanup() {
    Layer2Bridge().pmCloseAll();
  }

  // get:logs — a copy of the internal log list.
  List<String> get logs => List.from(_logs);

  // function:setBusy — triggers a UI refresh by calling notifyListeners.
  void setBusy() => notifyListeners();
  // function:setReady — triggers a UI refresh by calling notifyListeners.
  void setReady() => notifyListeners();
  // function:setSnifferRunning — triggers a UI refresh by calling notifyListeners.
  void setSnifferRunning(bool running) => notifyListeners();
}