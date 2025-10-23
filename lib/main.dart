import 'package:flutter/material.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';
import 'package:flutter_local_notifications/flutter_local_notifications.dart';
import 'dart:async';
import 'dart:convert';

// Initialize notification plugin
final FlutterLocalNotificationsPlugin flutterLocalNotificationsPlugin =
FlutterLocalNotificationsPlugin();

void main() async {
  WidgetsFlutterBinding.ensureInitialized();

  // Initialize notifications
  const AndroidInitializationSettings initializationSettingsAndroid =
  AndroidInitializationSettings('@mipmap/ic_launcher');

  const InitializationSettings initializationSettings = InitializationSettings(
    android: initializationSettingsAndroid,
  );

  await flutterLocalNotificationsPlugin.initialize(
    initializationSettings,
  );

  // Create notification channel for Android
  const AndroidNotificationChannel channel = AndroidNotificationChannel(
    'sous_vide_alerts', // id
    'Cooking Alerts', // name
    description: 'Notifications for sous vide cooking status',
    importance: Importance.high,
    playSound: true,
    enableVibration: true,
  );

  await flutterLocalNotificationsPlugin
      .resolvePlatformSpecificImplementation<AndroidFlutterLocalNotificationsPlugin>()
      ?.createNotificationChannel(channel);

  runApp(SousVideControllerApp());
}

class SousVideControllerApp extends StatelessWidget {
  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'Sous-Vide Controller',
      theme: ThemeData(
        primarySwatch: Colors.blue,
        useMaterial3: true,
      ),
      home: SousVideControllerPage(),
    );
  }
}

class SousVideControllerPage extends StatefulWidget {
  @override
  _SousVideControllerPageState createState() => _SousVideControllerPageState();
}

class _SousVideControllerPageState extends State<SousVideControllerPage> {
  // Chamber controls
  List<double> _chamberTemperatures = [55.0, 55.0, 55.0];
  List<TextEditingController> _timeControllers = [
    TextEditingController(text: '120'),
    TextEditingController(text: '120'),
    TextEditingController(text: '120'),
  ];
  List<bool> _chamberEnabled = [true, false, false];

  // Real-time status from ESP32
  List<double> _currentTemps = [0.0, 0.0, 0.0];
  List<double> _targetTemps = [0.0, 0.0, 0.0];  // Add target temps from ESP32
  List<int> _remainingTimes = [0, 0, 0];
  List<bool> _atTemperature = [false, false, false];
  List<bool> _timerStarted = [false, false, false];
  String _systemState = "IDLE";

  // Bluetooth
  BluetoothDevice? _connectedDevice;
  BluetoothCharacteristic? _txCharacteristic;
  BluetoothCharacteristic? _rxCharacteristic;
  bool _isConnecting = false;
  List<ScanResult> _scanResults = [];
  StreamSubscription? _dataSubscription;

  // Track notifications sent
  Set<String> _notificationsSent = {};

  @override
  void initState() {
    super.initState();
    _checkBluetoothPermissions();
  }

  @override
  void dispose() {
    _dataSubscription?.cancel();
    for (var controller in _timeControllers) {
      controller.dispose();
    }
    super.dispose();
  }

  Future<void> _checkBluetoothPermissions() async {
    await [
      Permission.location,
      Permission.bluetooth,
      Permission.bluetoothScan,
      Permission.bluetoothConnect,
      Permission.notification,
    ].request();
  }

  Future<void> _scanForDevices() async {
    if (!await FlutterBluePlus.isSupported) {
      _showMessage('Bluetooth not supported');
      return;
    }

    if (!await FlutterBluePlus.isOn) {
      _showMessage('Please turn on Bluetooth');
      return;
    }

    setState(() {
      _scanResults.clear();
      _isConnecting = true;
    });

    FlutterBluePlus.startScan(timeout: Duration(seconds: 10));

    FlutterBluePlus.scanResults.listen((results) {
      setState(() {
        _scanResults = results.where((r) => r.device.platformName.isNotEmpty).toList();
      });
    });

    await Future.delayed(Duration(seconds: 10));
    FlutterBluePlus.stopScan();
    setState(() {
      _isConnecting = false;
    });
  }

  Future<void> _connectToDevice(BluetoothDevice device) async {
    try {
      setState(() => _isConnecting = true);

      await device.connect(timeout: Duration(seconds: 15));

      // Discover services
      List<BluetoothService> services = await device.discoverServices();

      print("Found ${services.length} services");

      // Find Serial Port Profile service (SPP for Bluetooth Classic)
      // For ESP32 BluetoothSerial, we need to use the Serial service
      for (BluetoothService service in services) {
        print("Service UUID: ${service.uuid}");
        for (BluetoothCharacteristic characteristic in service.characteristics) {
          print("  Characteristic UUID: ${characteristic.uuid}");
          print("  Properties - Write: ${characteristic.properties.write}, Notify: ${characteristic.properties.notify}");

          if (characteristic.properties.write) {
            _txCharacteristic = characteristic;
            print("  -> Set as TX characteristic");
          }
          if (characteristic.properties.notify) {
            _rxCharacteristic = characteristic;
            await characteristic.setNotifyValue(true);
            print("  -> Set as RX characteristic, notifications enabled");

            // Listen for data from ESP32
            _dataSubscription = characteristic.lastValueStream.listen((value) {
              String data = utf8.decode(value);
              print("RAW DATA RECEIVED: '$data'");
              _parseESP32Data(data);
            });
          }
        }
      }

      setState(() {
        _connectedDevice = device;
        _isConnecting = false;
      });

      _showMessage('Connected to ${device.platformName}');
      print("Connection complete!");
    } catch (e) {
      setState(() => _isConnecting = false);
      _showMessage('Connection failed: $e');
      print("Connection error: $e");
    }
  }

  void _parseESP32Data(String data) {
    data = data.trim(); // Remove any whitespace/newlines
    print("Received from ESP32: $data");

    // Handle events
    if (data.startsWith("EVENT:")) {
      if (data.contains("TEMP_REACHED")) {
        int chamber = int.parse(data.split(":")[2].substring(1));
        _showNotification(
            'Temperature Reached!',
            'Chamber $chamber has reached target temperature'
        );
        _notificationsSent.add('TEMP_$chamber');
      } else if (data.contains("COMPLETE")) {
        int chamber = int.parse(data.split(":")[2].substring(1));
        _showNotification(
            'Cooking Complete!',
            'Chamber $chamber has finished cooking'
        );
        _notificationsSent.add('COMPLETE_$chamber');
      } else if (data.contains("STARTED")) {
        print("Cooking started - switching to RUNNING state");
        setState(() {
          _systemState = "RUNNING";
        });
      } else if (data.contains("STOPPED")) {
      print("Cooking stopped - switching to IDLE state");
      setState(() {
        _systemState = "IDLE";
      });
    }
      return;
    }

    // Parse status updates
    // Format: STATUS:C1:54.2:55:120:0:1,C2:61.8:62:88:0:0,C3:0:0:0:0:0|STATE:RUNNING
    if (data.startsWith("STATUS:")) {
      try {
        List<String> parts = data.split("|");
        String statusPart = parts[0].substring(7).trim(); // Remove "STATUS:" and trim
        String statePart = parts.length > 1 ? parts[1].substring(6).trim() : "IDLE"; // Remove "STATE:" and trim

        print("Status part: $statusPart");
        print("State part: '$statePart'"); // Single quotes to see any hidden chars

        List<String> chambers = statusPart.split(",");
        for (int i = 0; i < chambers.length && i < 3; i++) {
          List<String> values = chambers[i].split(":");
          if (values.length >= 6) {
            setState(() {
              _currentTemps[i] = double.tryParse(values[1]) ?? 0.0;
              _targetTemps[i] = double.tryParse(values[2]) ?? 0.0;  // Store target temp
              _remainingTimes[i] = int.tryParse(values[3]) ?? 0;
              _atTemperature[i] = values[4] == "1";
              _timerStarted[i] = values[5] == "1";
            });
            print("Chamber ${i+1}: Current:${_currentTemps[i]}°C, Target:${_targetTemps[i]}°C, ${_remainingTimes[i]}min, timer:${_timerStarted[i]}");
          }
        }

        setState(() {
          _systemState = statePart;
        });
        print("System state updated to: '$_systemState'");
        print("isRunning should be: ${_systemState == "RUNNING"}");
      } catch (e) {
        print("Error parsing status: $e");
      }
    }
  }

  Future<void> _sendSettingsToESP32() async {
    if (_connectedDevice == null || _txCharacteristic == null) {
      _showMessage('Not connected to device');
      return;
    }

    // Build command: SET:C1:55:120,C2:62:90,C3:0:0
    String command = "SET:";
    List<String> chamberSettings = [];

    for (int i = 0; i < 3; i++) {
      int temp = _chamberEnabled[i] ? _chamberTemperatures[i].toInt() : 0;
      String timeStr = _timeControllers[i].text.replaceAll(RegExp(r'[^0-9]'), '');
      int time = _chamberEnabled[i] ? (int.tryParse(timeStr) ?? 0) : 0;

      chamberSettings.add("C${i+1}:$temp:$time");
    }

    command += chamberSettings.join(",");
    command += "\n";

    try {
      await _txCharacteristic!.write(utf8.encode(command));
      _showMessage('Settings sent to cooker');
      print("Sent: $command");

      // Clear notification tracking when new settings sent
      _notificationsSent.clear();
    } catch (e) {
      _showMessage('Failed to send: $e');
    }
  }

  void _showNotification(String title, String body) async {
    // Show real system notification with sound
    const AndroidNotificationDetails androidDetails = AndroidNotificationDetails(
      'sous_vide_alerts',
      'Cooking Alerts',
      channelDescription: 'Notifications for sous vide cooking status',
      importance: Importance.high,
      priority: Priority.high,
      playSound: true,
      enableVibration: true,
      icon: '@mipmap/ic_launcher',
    );

    const NotificationDetails notificationDetails = NotificationDetails(
      android: androidDetails,
    );

    await flutterLocalNotificationsPlugin.show(
      DateTime.now().millisecond, // unique ID
      title,
      body,
      notificationDetails,
    );

    // Also show in-app message
    _showMessage(body);
  }

  void _showMessage(String message) {
    ScaffoldMessenger.of(context).showSnackBar(
      SnackBar(content: Text(message)),
    );
  }

  Widget _buildSettingsScreen() {
    // Calculate this INSIDE the method so it updates with state changes
    bool isRunning = _systemState == "RUNNING";
    print("Building settings screen, isRunning = $isRunning, _systemState = $_systemState");

    return SingleChildScrollView(
      child: Padding(
        padding: EdgeInsets.all(16.0),
        child: Column(
          children: [
            // Running Status Display (mirrors OLED) - ALWAYS AT TOP WHEN RUNNING
            if (isRunning) ...[
              Container(
                decoration: BoxDecoration(
                  color: Colors.green[700],
                  borderRadius: BorderRadius.circular(12),
                  boxShadow: [
                    BoxShadow(
                      color: Colors.green.withOpacity(0.5),
                      spreadRadius: 3,
                      blurRadius: 7,
                      offset: Offset(0, 3),
                    ),
                  ],
                ),
                child: Card(
                  color: Colors.green[700],
                  elevation: 0,
                  margin: EdgeInsets.zero,
                  child: Padding(
                    padding: EdgeInsets.all(16.0),
                    child: Column(
                      children: [
                        Row(
                          mainAxisAlignment: MainAxisAlignment.center,
                          children: [
                            Icon(Icons.play_circle, color: Colors.white, size: 32),
                            SizedBox(width: 12),
                            Text(
                              'RUNNING',
                              style: TextStyle(
                                fontSize: 24,
                                fontWeight: FontWeight.bold,
                                color: Colors.white,
                              ),
                            ),
                          ],
                        ),
                        SizedBox(height: 12),
                        Divider(color: Colors.white70, thickness: 2),
                        SizedBox(height: 8),
                        // Display exactly like OLED: C1:54->55C 120m
                        ...List.generate(3, (i) {
                          String line = "";
                          // Check if chamber is active based on target temp from ESP32
                          if (_targetTemps[i] >= 40) {
                            String timeStr = "";
                            if (!_timerStarted[i]) {
                              timeStr = "Heat";
                            } else if (_remainingTimes[i] > 0) {
                              timeStr = "${_remainingTimes[i]}m";
                            } else {
                              timeStr = "Done";
                            }
                            line = "C${i+1}: ${_currentTemps[i].toInt()}→${_targetTemps[i].toInt()}°C  $timeStr";
                          } else {
                            line = "C${i+1}: OFF";
                          }

                          return Padding(
                            padding: EdgeInsets.symmetric(vertical: 4),
                            child: Text(
                              line,
                              style: TextStyle(
                                fontSize: 18,
                                fontWeight: FontWeight.bold,
                                color: Colors.white,
                                fontFamily: 'Courier',
                              ),
                            ),
                          );
                        }),
                      ],
                    ),
                  ),
                ),
              ),
              SizedBox(height: 16),
            ],

            // Bluetooth Status
            Card(
              child: Padding(
                padding: EdgeInsets.all(16.0),
                child: Column(
                  children: [
                    Center(
                      child: Text(
                        'Bluetooth Status',
                        style: TextStyle(fontSize: 18, fontWeight: FontWeight.bold),
                      ),
                    ),
                    SizedBox(height: 8),
                    Text(
                      _connectedDevice != null
                          ? 'Connected to: ${_connectedDevice!.platformName}'
                          : 'Not connected',
                      style: TextStyle(
                        color: _connectedDevice != null ? Colors.green : Colors.red,
                        fontWeight: FontWeight.bold,
                      ),
                    ),
                    SizedBox(height: 4),
                    Text(
                      'System State: $_systemState',
                      style: TextStyle(
                        fontSize: 12,
                        fontWeight: FontWeight.bold,
                        color: Colors.blue,
                      ),
                    ),
                    SizedBox(height: 8),
                    Row(
                      mainAxisAlignment: MainAxisAlignment.center,
                      children: [
                        if (_connectedDevice == null)
                          ElevatedButton(
                            onPressed: _isConnecting ? null : _scanForDevices,
                            child: Text(
                              _isConnecting ? 'Scanning...' : 'Scan for Devices',
                              style: TextStyle(fontWeight: FontWeight.bold),
                            ),
                          ),
                        if (_connectedDevice != null)
                          ElevatedButton(
                            onPressed: () {
                              _connectedDevice!.disconnect();
                              setState(() {
                                _connectedDevice = null;
                                _txCharacteristic = null;
                                _rxCharacteristic = null;
                              });
                            },
                            style: ElevatedButton.styleFrom(
                              backgroundColor: Colors.red,
                              foregroundColor: Colors.white,
                            ),
                            child: Text('Disconnect', style: TextStyle(fontWeight: FontWeight.bold)),
                          ),
                      ],
                    ),
                  ],
                ),
              ),
            ),

            SizedBox(height: 16),

            // Device List (only show when not connected)
            if (_scanResults.isNotEmpty && _connectedDevice == null)
              Card(
                child: Padding(
                  padding: EdgeInsets.all(16.0),
                  child: Column(
                    children: [
                      Center(
                        child: Text(
                          'Available Devices',
                          style: TextStyle(fontSize: 16, fontWeight: FontWeight.bold),
                        ),
                      ),
                      SizedBox(height: 8),
                      ..._scanResults.take(5).map((result) => ListTile(
                        title: Text(
                          result.device.platformName,
                          style: TextStyle(fontWeight: FontWeight.bold),
                        ),
                        subtitle: Text(
                          result.device.remoteId.toString(),
                          style: TextStyle(fontWeight: FontWeight.bold, fontSize: 10),
                        ),
                        trailing: ElevatedButton(
                          onPressed: () => _connectToDevice(result.device),
                          child: Text('Connect', style: TextStyle(fontWeight: FontWeight.bold)),
                        ),
                      )).toList(),
                    ],
                  ),
                ),
              ),

            SizedBox(height: 16),

            // Chamber Settings - ONLY SHOW WHEN NOT RUNNING
            if (!isRunning) ...[
              ...List.generate(3, (index) => Padding(
                padding: EdgeInsets.only(bottom: 16.0),
                child: Opacity(
                  opacity: _chamberEnabled[index] ? 1.0 : 0.5,
                  child: Card(
                    child: Padding(
                      padding: EdgeInsets.all(16.0),
                      child: Column(
                        children: [
                          Row(
                            children: [
                              Checkbox(
                                value: _chamberEnabled[index],
                                onChanged: (value) {
                                  setState(() {
                                    _chamberEnabled[index] = value ?? false;
                                  });
                                },
                              ),
                              Expanded(
                                child: Center(
                                  child: Text(
                                    'Chamber ${index + 1}',
                                    style: TextStyle(fontSize: 18, fontWeight: FontWeight.bold),
                                  ),
                                ),
                              ),
                              SizedBox(width: 48),
                            ],
                          ),
                          SizedBox(height: 16),
                          Text(
                            'Temperature: ${_chamberTemperatures[index].toInt()}°C',
                            style: TextStyle(fontWeight: FontWeight.bold),
                          ),
                          Slider(
                            value: _chamberTemperatures[index],
                            min: 40,
                            max: 90,
                            divisions: 50,
                            label: '${_chamberTemperatures[index].toInt()}°C',
                            onChanged: _chamberEnabled[index] ? (value) {
                              setState(() {
                                _chamberTemperatures[index] = value;
                              });
                            } : null,
                          ),
                          SizedBox(height: 16),
                          Text(
                            'Cooking Time:',
                            style: TextStyle(fontWeight: FontWeight.bold),
                          ),
                          SizedBox(height: 8),
                          TextField(
                            controller: _timeControllers[index],
                            enabled: _chamberEnabled[index],
                            decoration: InputDecoration(
                              labelText: 'Minutes',
                              labelStyle: TextStyle(fontWeight: FontWeight.bold),
                              border: OutlineInputBorder(),
                              suffixText: 'min',
                              suffixStyle: TextStyle(fontWeight: FontWeight.bold),
                            ),
                            style: TextStyle(fontWeight: FontWeight.bold),
                            keyboardType: TextInputType.number,
                          ),
                        ],
                      ),
                    ),
                  ),
                ),
              )),

              SizedBox(height: 24),

              // Send Settings Button - ONLY SHOW WHEN NOT RUNNING
              Center(
                child: ElevatedButton(
                  onPressed: () {
                    print("Send button pressed. Connected: ${_connectedDevice != null}, State: $_systemState");
                    if (_connectedDevice != null && _systemState != "RUNNING") {
                      _sendSettingsToESP32();
                    } else {
                      print("Button disabled - cooker is running or not connected");
                    }
                  },
                  style: ElevatedButton.styleFrom(
                    backgroundColor: (_systemState == "RUNNING") ? Colors.grey : Colors.blue,
                    foregroundColor: Colors.white,
                    padding: EdgeInsets.symmetric(horizontal: 32, vertical: 16),
                  ),
                  child: Text(
                    _systemState == "RUNNING"
                        ? 'Cooker is Running...'
                        : 'Send Settings to Cooker',
                    style: TextStyle(fontSize: 18, fontWeight: FontWeight.bold),
                  ),
                ),
              ),
            ],

            SizedBox(height: 80),
          ],
        ),
      ),
    );
  }

  Widget _buildRunningScreen() {
    return SingleChildScrollView(
      child: Padding(
        padding: EdgeInsets.all(16.0),
        child: Column(
          children: [
            // Status Header
            Card(
              color: Colors.green[50],
              child: Padding(
                padding: EdgeInsets.all(16.0),
                child: Column(
                  children: [
                    Icon(Icons.check_circle, color: Colors.green, size: 48),
                    SizedBox(height: 8),
                    Text(
                      'Cooking Cycle Running',
                      style: TextStyle(fontSize: 20, fontWeight: FontWeight.bold),
                    ),
                    SizedBox(height: 4),
                    Text(
                      'Monitor progress below',
                      style: TextStyle(fontSize: 14, fontWeight: FontWeight.bold, color: Colors.grey[600]),
                    ),
                  ],
                ),
              ),
            ),

            SizedBox(height: 16),

            // Chamber Status Cards
            ...List.generate(3, (index) {
              bool isEnabled = _targetTemps[index] >= 40;  // Use target from ESP32

              return Padding(
                padding: EdgeInsets.only(bottom: 16.0),
                child: Card(
                  color: isEnabled ? Colors.white : Colors.grey[200],
                  child: Padding(
                    padding: EdgeInsets.all(16.0),
                    child: Column(
                      children: [
                        Row(
                          mainAxisAlignment: MainAxisAlignment.spaceBetween,
                          children: [
                            Text(
                              'Chamber ${index + 1}',
                              style: TextStyle(fontSize: 18, fontWeight: FontWeight.bold),
                            ),
                            if (isEnabled)
                              Container(
                                padding: EdgeInsets.symmetric(horizontal: 12, vertical: 4),
                                decoration: BoxDecoration(
                                  color: _atTemperature[index] ? Colors.green : Colors.orange,
                                  borderRadius: BorderRadius.circular(12),
                                ),
                                child: Text(
                                  _atTemperature[index] ? 'At Temp' : 'Heating',
                                  style: TextStyle(color: Colors.white, fontWeight: FontWeight.bold),
                                ),
                              ),
                          ],
                        ),
                        SizedBox(height: 12),

                        if (isEnabled) ...[
                          Row(
                            mainAxisAlignment: MainAxisAlignment.spaceAround,
                            children: [
                              Column(
                                children: [
                                  Text('Current', style: TextStyle(fontSize: 12, fontWeight: FontWeight.bold)),
                                  Text(
                                    '${_currentTemps[index].toStringAsFixed(1)}°C',
                                    style: TextStyle(fontSize: 24, fontWeight: FontWeight.bold, color: Colors.blue),
                                  ),
                                ],
                              ),
                              Icon(Icons.arrow_forward, size: 32),
                              Column(
                                children: [
                                  Text('Target', style: TextStyle(fontSize: 12, fontWeight: FontWeight.bold)),
                                  Text(
                                    '${_targetTemps[index].toInt()}°C',
                                    style: TextStyle(fontSize: 24, fontWeight: FontWeight.bold, color: Colors.green),
                                  ),
                                ],
                              ),
                            ],
                          ),
                          SizedBox(height: 12),
                          Divider(),
                          SizedBox(height: 8),
                          Row(
                            mainAxisAlignment: MainAxisAlignment.center,
                            children: [
                              Icon(Icons.timer, color: Colors.blue),
                              SizedBox(width: 8),
                              Text(
                                _timerStarted[index]
                                    ? 'Time Remaining: ${_remainingTimes[index]} min'
                                    : 'Waiting for temperature...',
                                style: TextStyle(fontSize: 16, fontWeight: FontWeight.bold),
                              ),
                            ],
                          ),
                          if (_remainingTimes[index] == 0 && _timerStarted[index])
                            Padding(
                              padding: EdgeInsets.only(top: 8),
                              child: Text(
                                '✓ COMPLETE',
                                style: TextStyle(
                                  fontSize: 18,
                                  fontWeight: FontWeight.bold,
                                  color: Colors.green,
                                ),
                              ),
                            ),
                        ] else ...[
                          Text(
                            'OFF',
                            style: TextStyle(fontSize: 20, fontWeight: FontWeight.bold, color: Colors.grey),
                          ),
                        ],
                      ],
                    ),
                  ),
                ),
              );
            }),

            SizedBox(height: 80),
          ],
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    bool isRunning = _systemState == "RUNNING";

    return Scaffold(
      appBar: AppBar(
        title: Text('Sous-Vide Controller App'),
        backgroundColor: Colors.black,
        foregroundColor: Colors.white,
        actions: [
          if (_connectedDevice != null)
            Padding(
              padding: EdgeInsets.all(8.0),
              child: Icon(
                Icons.bluetooth_connected,
                color: Colors.white,
              ),
            ),
        ],
      ),
      body: _buildSettingsScreen(), // Always show settings screen with status box
    );
  }
}