// AlertMode.dart — PC-side alert screen for making the phone scream.
// Shows a volume slider and a seconds input box.
// Big red Scream button sends al:volume:seconds|LA:AA|0 to the phone.
// Dart UI only — send goes via Layer2Bridge.
import 'package:flutter/material.dart';
import 'layer2_bridge.dart';

// class:AlertModePage — stateful page with volume slider, seconds box, and scream button.
class AlertModePage extends StatefulWidget {
  const AlertModePage({super.key});
  @override
  State<AlertModePage> createState() => _AlertModePageState();
}

// class:_AlertModePageState — holds volume and seconds state, builds the UI, sends the al command. calls: Layer2Bridge().send.
class _AlertModePageState extends State<AlertModePage> {
  // _volume — current slider value 0-15
  double _volume = 5;
  // _secondsCtrl — text controller for the seconds input box
  final TextEditingController _secondsCtrl = TextEditingController(text: '5');
  // _screaming — true while scream was just fired, briefly flips button color
  bool _screaming = false;

  // function:_sendScream — reads volume + seconds, sends al:volume:seconds|LA:AA|0 via Layer2Bridge. calls: Layer2Bridge().send.
  void _sendScream() {
    final secs = int.tryParse(_secondsCtrl.text.trim()) ?? 5;
    final vol = _volume.round();
    final msg = 'al:$vol:$secs|LA:AA|0';
    Layer2Bridge().send(msg);
    setState(() => _screaming = true);
    Future.delayed(const Duration(milliseconds: 600), () {
      if (mounted) setState(() => _screaming = false);
    });
  }

  // function:dispose — cleans up the seconds text controller. calls: _secondsCtrl.dispose.
  @override
  void dispose() {
    _secondsCtrl.dispose();
    super.dispose();
  }

  // function:build — renders the alert page with back button, volume slider, seconds box, and big red scream button. calls: _sendScream.
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: const Color(0xFF0A0A0A),
      body: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 40, vertical: 30),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            // back button
            GestureDetector(
              onTap: () => Navigator.pop(context),
              child: const Icon(Icons.arrow_back, color: Colors.white54, size: 22),
            ),
            const SizedBox(height: 32),
            const Text(
              'Alert Mode',
              style: TextStyle(fontSize: 26, fontWeight: FontWeight.bold, color: Colors.white),
            ),
            const SizedBox(height: 8),
            const Text(
              'Make the phone scream so you find it 📢',
              style: TextStyle(color: Colors.white38, fontSize: 13),
            ),
            const SizedBox(height: 48),

            // volume slider
            const Text('Volume', style: TextStyle(color: Colors.white54, fontSize: 13)),
            const SizedBox(height: 8),
            Row(
              children: [
                const Icon(Icons.volume_down, color: Colors.white38, size: 18),
                Expanded(
                  child: Slider(
                    value: _volume,
                    min: 0,
                    max: 15,
                    divisions: 15,
                    activeColor: const Color(0xFFDD4646),
                    inactiveColor: const Color(0xFF3A3A3A),
                    onChanged: (v) => setState(() => _volume = v),
                  ),
                ),
                const Icon(Icons.volume_up, color: Colors.white38, size: 18),
                const SizedBox(width: 10),
                Text(
                  _volume.round().toString(),
                  style: const TextStyle(color: Colors.white, fontWeight: FontWeight.bold, fontSize: 15),
                ),
              ],
            ),
            const SizedBox(height: 32),

            // seconds box
            const Text('Seconds', style: TextStyle(color: Colors.white54, fontSize: 13)),
            const SizedBox(height: 8),
            SizedBox(
              width: 100,
              child: TextField(
                controller: _secondsCtrl,
                keyboardType: TextInputType.number,
                style: const TextStyle(color: Colors.white, fontSize: 16, fontWeight: FontWeight.bold),
                textAlign: TextAlign.center,
                decoration: InputDecoration(
                  contentPadding: const EdgeInsets.symmetric(vertical: 10),
                  enabledBorder: OutlineInputBorder(
                    borderRadius: BorderRadius.circular(8),
                    borderSide: const BorderSide(color: Color(0xFF3A3A3A)),
                  ),
                  focusedBorder: OutlineInputBorder(
                    borderRadius: BorderRadius.circular(8),
                    borderSide: const BorderSide(color: Color(0xFFDD4646)),
                  ),
                ),
              ),
            ),
            const Spacer(),

            // big red scream button
            SizedBox(
              width: double.infinity,
              height: 64,
              child: ElevatedButton.icon(
                icon: Icon(
                  Icons.campaign,
                  size: 28,
                  color: _screaming ? const Color(0xFFDD4646) : Colors.white,
                ),
                label: Text(
                  _screaming ? 'Sent!' : 'Scream',
                  style: TextStyle(
                    fontSize: 20,
                    fontWeight: FontWeight.bold,
                    color: _screaming ? const Color(0xFFDD4646) : Colors.white,
                  ),
                ),
                style: ElevatedButton.styleFrom(
                  backgroundColor: _screaming ? const Color(0xFF1A1A1A) : const Color(0xFFDD4646),
                  shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(14)),
                  elevation: 0,
                ),
                onPressed: _sendScream,
              ),
            ),
            const SizedBox(height: 16),
          ],
        ),
      ),
    );
  }
}