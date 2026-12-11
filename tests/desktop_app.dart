import 'dart:ui' as ui;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

void main(List<String> args) => desktopMain(args);

@pragma('vm:entry-point')
void desktopMain(List<String> args) {
  WidgetsFlutterBinding.ensureInitialized();
  debugPrint(
    'desktop: args=${args.join(",")} route=${ui.PlatformDispatcher.instance.defaultRouteName}',
  );
  if (args.contains('single-window')) {
    WidgetsBinding.instance.addPostFrameCallback((_) async {
      const windows = MethodChannel(
        'flutter_wayland/window',
        JSONMethodCodec(),
      );
      final id = await windows.invokeMethod<int>('createWindow', {
        'title': 'Unexpected second window',
      });
      debugPrint('desktop: secondary window=$id');
    });
  }
  var cancelExit = true;
  AppLifecycleListener(
    onStateChange: (state) => debugPrint('desktop: lifecycle=${state.name}'),
    onExitRequested: () async {
      if (cancelExit) {
        cancelExit = false;
        return ui.AppExitResponse.cancel;
      }
      debugPrint('desktop: exit requested');
      return ui.AppExitResponse.exit;
    },
  );
  runApp(const MaterialApp(home: DesktopApp()));
}

class DesktopApp extends StatefulWidget {
  const DesktopApp({super.key});

  @override
  State<DesktopApp> createState() => _DesktopAppState();
}

class _DesktopAppState extends State<DesktopApp> {
  final TextEditingController controller = TextEditingController();

  @override
  void initState() {
    super.initState();
    HardwareKeyboard.instance.addHandler(onKey);
    controller.addListener(() {
      final value = controller.value;
      debugPrint(
        'desktop: text=${value.text} selection=${value.selection.baseOffset},${value.selection.extentOffset} composing=${value.composing.start},${value.composing.end}',
      );
    });
  }

  @override
  void dispose() {
    HardwareKeyboard.instance.removeHandler(onKey);
    controller.dispose();
    super.dispose();
  }

  Future<void> readClipboard() async {
    final result = await Clipboard.getData(Clipboard.kTextPlain);
    debugPrint('desktop: clipboard=${result?.text}');
  }

  Future<void> logKeyboardState() async {
    final keys = await SystemChannels.keyboard.invokeMapMethod<int, int>(
      'getKeyboardState',
    );
    debugPrint(
      'desktop: native F10=${keys?.containsValue(LogicalKeyboardKey.f10.keyId) ?? false}',
    );
  }

  Future<void> requestExit() async {
    final result = await ServicesBinding.instance.exitApplication(
      ui.AppExitType.cancelable,
    );
    debugPrint('desktop: app exit=${result.name}');
  }

  bool onKey(KeyEvent event) {
    if (event is KeyRepeatEvent) {
      debugPrint('desktop: repeat=${event.character}');
    }
    if (event is! KeyDownEvent) {
      return false;
    }
    if (event.logicalKey == LogicalKeyboardKey.f7) {
      requestExit();
    } else if (event.logicalKey == LogicalKeyboardKey.f8) {
      Clipboard.setData(const ClipboardData(text: '来自 Flutter 🙂'));
    } else if (event.logicalKey == LogicalKeyboardKey.f9) {
      readClipboard();
    } else if (event.logicalKey == LogicalKeyboardKey.f10) {
      logKeyboardState();
    } else {
      return false;
    }
    return true;
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: Center(
        child: SizedBox(
          width: 440,
          child: TextField(
            autofocus: true,
            controller: controller,
            decoration: const InputDecoration(
              labelText: 'Wayland desktop input',
            ),
            onSubmitted: (value) => debugPrint('desktop: submitted=$value'),
          ),
        ),
      ),
    );
  }
}
