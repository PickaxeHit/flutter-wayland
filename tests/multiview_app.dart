import 'dart:async';
import 'dart:ui' as ui;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

const windows = MethodChannel('flutter_wayland/window', JSONMethodCodec());

void main() {
  WidgetsFlutterBinding.ensureInitialized();
  runWidget(const WindowApp());
}

class WindowApp extends StatefulWidget {
  const WindowApp({super.key});

  @override
  State<WindowApp> createState() => _WindowAppState();
}

class _WindowAppState extends State<WindowApp> with WidgetsBindingObserver {
  bool opened = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    WidgetsBinding.instance.addPostFrameCallback((_) => openWhenReady());
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  @override
  void didChangeMetrics() {
    setState(() {});
    openWhenReady();
  }

  void openWhenReady() {
    if (opened || ui.PlatformDispatcher.instance.views.length < 2) return;
    opened = true;
    unawaited(exerciseDynamicWindow());
  }

  Future<void> exerciseDynamicWindow() async {
    final id = await windows.invokeMethod<int>('createWindow', {
      'title': 'Wayland dynamic window',
      'width': 420,
      'height': 320,
    });
    debugPrint('multiview: created $id');
    await Future<void>.delayed(const Duration(seconds: 2));
    if (id == null) return;
    final closed = await windows.invokeMethod<bool>('closeWindow', id);
    debugPrint('multiview: closed $id: $closed');
  }

  @override
  Widget build(BuildContext context) {
    return ViewCollection(
      views: [
        for (final view in ui.PlatformDispatcher.instance.views)
          View(
            key: ValueKey(view.viewId),
            view: view,
            child: MaterialApp(home: WindowContents(id: view.viewId)),
          ),
      ],
    );
  }
}

class WindowContents extends StatefulWidget {
  const WindowContents({required this.id, super.key});
  final int id;

  @override
  State<WindowContents> createState() => _WindowContentsState();
}

class _WindowContentsState extends State<WindowContents> {
  Size? previousSize;

  @override
  void dispose() {
    debugPrint('multiview: disposed ${widget.id}');
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: [
        Colors.blue,
        Colors.green,
        Colors.deepOrange,
      ][widget.id % 3],
      body: LayoutBuilder(
        builder: (context, constraints) {
          final size = constraints.biggest;
          if (size != previousSize) {
            previousSize = size;
            debugPrint(
              'multiview: view ${widget.id} size ${size.width.toInt()}x${size.height.toInt()}',
            );
          }
          return Listener(
            behavior: HitTestBehavior.opaque,
            onPointerDown: (_) => debugPrint('multiview: pointer ${widget.id}'),
            child: Column(
              children: [
                Container(height: 48, color: Colors.yellow),
                Text(
                  'Flutter View ${widget.id}',
                  style: const TextStyle(color: Colors.white),
                ),
                Padding(
                  padding: const EdgeInsets.all(12),
                  child: TextField(
                    autofocus: true,
                    onChanged: (value) =>
                        debugPrint('multiview: input ${widget.id}: $value'),
                  ),
                ),
              ],
            ),
          );
        },
      ),
    );
  }
}
