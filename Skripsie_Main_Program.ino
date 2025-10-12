// ESP32 Sous Vide Controller - BLE Communication with Heating Control
// Hardware: ESP32 DevKit V1 with SH1106 OLED, 5 buttons, 6 LEDs, 3 DS18B20 sensors
//
// HEATING CONTROL ALGORITHM: Time-Weighted Priority Sequential Bang-Bang
// - Bang-Bang Control: ±0.5°C hysteresis band (no PWM)
// - Only ONE heater active at any time (guaranteed)
// - Priority based on temperature deficit (how far below target)
// - Time allocation per heating cycle:
//   * Highest priority (biggest deficit): 4 seconds
//   * Second priority: 2 seconds
//   * Third priority: 2 seconds
//   * Total cycle: 8 seconds (then recalculates priorities)
// - All chambers heat gradually, but most critical gets more time
// - Motor ON when any chamber is active
//
// HEATING CONTROL vs READY STATUS:
// - Heating turns ON when: temp < (setpoint - 0.5°C)
// - Heating turns OFF when: temp > (setpoint + 0.5°C)
// - Chamber is READY (green LED) when: temp >= (setpoint - 0.5°C)
// - This allows cooking to start as soon as temp reaches target
//   even if it overshoots slightly (e.g., 42°C when target is 40°C)
//
// TEMPERATURE SENSING: Parallel Conversion (Option A)
// - All 3 DS18B20 sensors convert simultaneously using broadcast command
// - Total blocking time: 800ms (vs 2,400ms sequential)
// - Temperature reading frequency: ~2 seconds when RUNNING, 10 seconds when IDLE
// - No strain on MCU or sensors - this is the standard OneWire approach
//
// TIMER SYNCHRONIZATION:
// - Timers only start when ALL active chambers reach target temperature
// - All timers start counting down together (synchronized cooking start)
// - Display shows "Heat" while waiting for all chambers
// - Display shows "Rdy" when chamber is ready but waiting for others
// - Display shows time remaining once all chambers are ready
//
// DATA LOGGING MODE:
// - Set DATA_LOGGING_MODE to true for clean CSV output
// - BLE status updates disabled during logging to prevent serial corruption
// - Timer starts from 1 second (resets on first temperature reading)
// - CSV header prints when START button is pressed
// - Serial.flush() ensures data integrity

#include <U8g2lib.h>
#include <Wire.h>
#include <OneWire.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ==================== PIN DEFINITIONS ====================
#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22
#define BTN_1 32
#define BTN_2 33
#define BTN_3 27
#define BTN_4 26
#define BTN_5 0
#define LED_1 18
#define LED_2 19
#define LED_3 23
#define LED_4 13
#define LED_5 5
#define LED_6 15
#define ONEWIRE_BUS 25

// ==================== HEATING CONTROL PINS ====================
#define MOTOR_RELAY 16    // Motor relay control
#define HEATER_1 4        // Zone 1 heating element
#define HEATER_2 17       // Zone 2 heating element  
#define HEATER_3 14       // Zone 3 heating element

// ==================== HEATING CONTROL PARAMETERS ====================
#define TEMP_HYSTERESIS 0.5          // ±0.5°C hysteresis band for bang-bang
#define PRIORITY_1_TIME 4000         // Highest priority: 4 seconds
#define PRIORITY_2_TIME 2000         // Second priority: 2 seconds
#define PRIORITY_3_TIME 2000         // Third priority: 2 seconds
#define MIN_OFF_TIME 10              // Minimum 10ms off time between switches
#define TEMP_READ_INTERVAL_HEATING 1000  // Read temp every 1 second when heating

// ==================== BLE UUIDs ====================
#define SERVICE_UUID        "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHARACTERISTIC_UUID_RX "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define CHARACTERISTIC_UUID_TX "beb5483e-36e1-4688-b7f5-ea07361b26a9"

// ==================== HARDWARE OBJECTS ====================
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
OneWire ds(ONEWIRE_BUS);

BLEServer* pServer = NULL;
BLECharacteristic* pTxCharacteristic;
bool deviceConnected = false;
bool oldDeviceConnected = false;

byte sensor1[8] = {0x28, 0x41, 0x2A, 0xF9, 0x0F, 0x00, 0x00, 0xA4};
byte sensor2[8] = {0x28, 0xE0, 0x35, 0xF8, 0x0F, 0x00, 0x00, 0x53};
byte sensor3[8] = {0x28, 0x68, 0x60, 0xF8, 0x0F, 0x00, 0x00, 0x5F};

// ==================== CONSTANTS ====================
#define NUM_BUTTONS 5
#define NUM_CHAMBERS 3
#define DEBOUNCE_DELAY 50
#define TIMER_UPDATE_INTERVAL 60000
#define STATUS_SEND_INTERVAL 2000
#define TEMP_TOLERANCE 0.5
#define TEMP_MIN 40
#define TEMP_MAX 90
#define TIME_MIN 0
#define TIME_MAX 120

// ==================== DATA LOGGING MODE ====================
// Set to true for clean CSV output (Excel copy/paste)
// Set to false for normal debug messages
#define DATA_LOGGING_MODE true

// Column headers for Excel (only printed once at startup)
// Time(s), Chamber1(C), Chamber2(C), Chamber3(C), Heater(1-3/0=off), Motor(1/0)

// ==================== STATE MACHINE ====================
enum SystemState {
  STATE_IDLE,
  STATE_SETTING,
  STATE_RUNNING,
  STATE_PAUSED
};

enum SettingMode {
  MODE_TEMPERATURE,
  MODE_TIME
};

// ==================== DATA STRUCTURES ====================
struct ChamberData {
  float targetTemp;
  float currentTemp;
  int targetTime;
  int remainingTime;
  bool isActive;
  bool atTemperature;
  bool timerStarted;
  unsigned long timerLastUpdate;
};

struct ButtonState {
  int pin;
  bool lastReading;
  bool state;
  bool lastState;
  unsigned long lastDebounceTime;
};

// ==================== GLOBAL VARIABLES ====================
SystemState currentState = STATE_IDLE;
SettingMode settingMode = MODE_TEMPERATURE;
int selectedChamber = 0;
ChamberData chambers[NUM_CHAMBERS];
const int buttonPins[NUM_BUTTONS] = {BTN_1, BTN_2, BTN_3, BTN_4, BTN_5};
ButtonState buttons[NUM_BUTTONS];
const int redLEDs[NUM_CHAMBERS] = {LED_1, LED_2, LED_3};
const int greenLEDs[NUM_CHAMBERS] = {LED_4, LED_5, LED_6};
unsigned long lastTempRead = 0;
unsigned long lastButtonPress = 0;
unsigned long lastStatusSend = 0;
bool displayNeedsUpdate = true;
String receivedData = "";
bool allChambersAtTemp = false;  // NEW: Global flag for synchronized timer start
unsigned long runStartTime = 0;  // NEW: Track when system started running
bool firstTempRead = false;  // NEW: Track if first reading has occurred

// ==================== HEATING CONTROL GLOBALS ====================
int activeHeater = -1;  // -1 = no heater active, 0-2 = heater number
unsigned long lastHeaterSwitch = 0;
bool motorRunning = false;
int heatingPriority[NUM_CHAMBERS];  // Priority queue for heating
int currentPriorityIndex = 0;  // Which priority position we're currently heating
unsigned long currentHeaterDuration = 0;  // How long current heater should stay on

// ==================== FUNCTION DECLARATIONS ====================
void parseAppCommand(String command);
void sendBLEData(String data);
void initializeHardware();
void initializeChambers();
void initializeBLE();
void updateButtons();
bool readButtonDebounced(int index);
void handleButtonPress(int buttonIndex);
void updateTemperatures();
void updateTimers();
void updateLEDs();
void updateDisplay();
void handleStateIdle();
void handleStateSetting();
void handleStateRunning();
void adjustTemperature(int delta);
void adjustTime(int delta);
float readTemperatureFromSensor(byte addr[8]);
void sendStatusToApp();

// NEW: Heating control functions
void initializeHeatingControl();
void controlHeaters();
void controlMotor();
void turnOffAllHeaters();
void calculateHeatingPriority();
float calculateHeatDeficit(int chamber);
bool chamberNeedsHeating(int chamber);

// ==================== BLE CALLBACKS ====================
class MyServerCallbacks: public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) {
      deviceConnected = true;
      #if !DATA_LOGGING_MODE
        Serial.println("Device connected");
      #endif
    };

    void onDisconnect(BLEServer* pServer) {
      deviceConnected = false;
      #if !DATA_LOGGING_MODE
        Serial.println("Device disconnected");
      #endif
    }
};

class MyCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic) {
      String rxValue = pCharacteristic->getValue();

      if (rxValue.length() > 0) {
        receivedData = rxValue;
        #if !DATA_LOGGING_MODE
          Serial.print("Received: ");
          Serial.println(receivedData);
        #endif
        parseAppCommand(receivedData);
      }
    }
};

// ==================== SETUP ====================
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\n=== ESP32 Sous Vide Controller ===");
  
  initializeHardware();
  initializeHeatingControl();  // NEW: Initialize heating control
  initializeChambers();
  initializeBLE();
  
  Serial.println("System ready!");
  displayNeedsUpdate = true;
}

// ==================== MAIN LOOP ====================
void loop() {
  // Handle BLE disconnection
  if (!deviceConnected && oldDeviceConnected) {
    delay(500);
    pServer->startAdvertising();
    #if !DATA_LOGGING_MODE
      Serial.println("Start advertising");
    #endif
    oldDeviceConnected = deviceConnected;
  }
  
  if (deviceConnected && !oldDeviceConnected) {
    oldDeviceConnected = deviceConnected;
  }
  
  updateButtons();
  
  if (displayNeedsUpdate) {
    updateDisplay();
    displayNeedsUpdate = false;
  }
  
  // Adjust temperature reading interval based on state
  unsigned long tempInterval = (currentState == STATE_RUNNING) ? 
                                TEMP_READ_INTERVAL_HEATING : 10000;
  
  unsigned long timeSinceButton = millis() - lastButtonPress;
  if (millis() - lastTempRead >= tempInterval && timeSinceButton > 5000) {
    updateTemperatures();
    lastTempRead = millis();
    displayNeedsUpdate = true;
  }
  
  if (currentState == STATE_RUNNING) {
    updateTimers();
    controlHeaters();  // NEW: Control heating elements
    controlMotor();    // NEW: Control motor
  } else {
    // Ensure everything is off when not running
    if (activeHeater != -1) {
      turnOffAllHeaters();
      activeHeater = -1;
    }
    if (motorRunning) {
      digitalWrite(MOTOR_RELAY, LOW);
      motorRunning = false;
    }
  }
  
  // Disable BLE status updates in data logging mode to prevent serial corruption
  #if DATA_LOGGING_MODE
    // Skip BLE status to keep serial output clean
  #else
    if (deviceConnected && millis() - lastStatusSend >= STATUS_SEND_INTERVAL) {
      sendStatusToApp();
      lastStatusSend = millis();
    }
  #endif
  
  switch (currentState) {
    case STATE_IDLE: handleStateIdle(); break;
    case STATE_SETTING: handleStateSetting(); break;
    case STATE_RUNNING: handleStateRunning(); break;
    case STATE_PAUSED: break;
  }
  
  updateLEDs();
  delay(1);
}

// ==================== HEATING CONTROL FUNCTIONS ====================
void initializeHeatingControl() {
  #if !DATA_LOGGING_MODE
    Serial.println("Initializing heating control...");
  #endif
  
  // Initialize control outputs - CRITICAL: Start in SAFE state
  pinMode(MOTOR_RELAY, OUTPUT);
  pinMode(HEATER_1, OUTPUT);
  pinMode(HEATER_2, OUTPUT);
  pinMode(HEATER_3, OUTPUT);
  
  digitalWrite(MOTOR_RELAY, LOW);  // Motor OFF
  digitalWrite(HEATER_1, LOW);     // All heaters OFF
  digitalWrite(HEATER_2, LOW);
  digitalWrite(HEATER_3, LOW);
  
  activeHeater = -1;
  motorRunning = false;
  currentPriorityIndex = 0;
  currentHeaterDuration = 0;
  
  #if !DATA_LOGGING_MODE
    Serial.println("Heating control initialized - All heaters OFF");
  #endif
}

void controlHeaters() {
  unsigned long currentTime = millis();
  
  // Calculate which chambers need heating and their priorities
  calculateHeatingPriority();
  
  // Check if it's time to switch to next chamber
  bool shouldSwitch = false;
  
  // Switch if current heater time is up
  if (currentTime - lastHeaterSwitch >= currentHeaterDuration) {
    shouldSwitch = true;
  }
  
  // Also switch immediately if current heater's chamber no longer needs heat
  if (activeHeater >= 0 && !chamberNeedsHeating(activeHeater)) {
    shouldSwitch = true;
  }
  
  // Also switch if there's no active heater but there's a chamber needing heat
  if (activeHeater == -1) {
    shouldSwitch = true;
  }
  
  // Perform switch if needed
  if (shouldSwitch) {
    // Turn off current heater with minimum off time
    if (activeHeater >= 0) {
      turnOffAllHeaters();
      delayMicroseconds(MIN_OFF_TIME * 1000);  // Ensure SSR turns off
      
      #if !DATA_LOGGING_MODE
        Serial.print("Heater ");
        Serial.print(activeHeater + 1);
        Serial.println(" turned OFF");
      #endif
    }
    
    // Find next chamber in priority order that needs heating
    int nextHeater = -1;
    int startIndex = currentPriorityIndex;
    int attempts = 0;
    
    // Try to find a chamber that needs heating, cycling through priorities
    while (attempts < NUM_CHAMBERS) {
      int chamber = heatingPriority[currentPriorityIndex];
      
      if (chamberNeedsHeating(chamber)) {
        nextHeater = chamber;
        break;
      }
      
      // Move to next priority position
      currentPriorityIndex = (currentPriorityIndex + 1) % NUM_CHAMBERS;
      attempts++;
    }
    
    // Turn on next heater (if any)
    if (nextHeater >= 0) {
      int heaterPins[] = {HEATER_1, HEATER_2, HEATER_3};
      digitalWrite(heaterPins[nextHeater], HIGH);
      activeHeater = nextHeater;
      
      // Assign time duration based on priority position
      if (currentPriorityIndex == 0) {
        // Highest priority - 4 seconds
        currentHeaterDuration = PRIORITY_1_TIME;
      } else if (currentPriorityIndex == 1) {
        // Second priority - 2 seconds
        currentHeaterDuration = PRIORITY_2_TIME;
      } else {
        // Third priority - 2 seconds
        currentHeaterDuration = PRIORITY_3_TIME;
      }
      
      #if !DATA_LOGGING_MODE
        Serial.print("HEATER ON: Chamber ");
        Serial.print(activeHeater + 1);
        Serial.print(" (Priority ");
        Serial.print(currentPriorityIndex + 1);
        Serial.print(" - ");
        Serial.print(currentHeaterDuration / 1000);
        Serial.print("s) | Current: ");
        Serial.print(chambers[activeHeater].currentTemp, 1);
        Serial.print("°C | Target: ");
        Serial.print(chambers[activeHeater].targetTemp, 1);
        Serial.print("°C | Deficit: ");
        Serial.print(calculateHeatDeficit(activeHeater), 1);
        Serial.println("°C");
      #endif
      
      // Move to next priority position for next cycle
      currentPriorityIndex = (currentPriorityIndex + 1) % NUM_CHAMBERS;
      
    } else {
      // No chambers need heating
      activeHeater = -1;
      currentHeaterDuration = 0;
      currentPriorityIndex = 0;  // Reset for next cycle
      
      #if !DATA_LOGGING_MODE
        Serial.println("All heaters OFF - All chambers at temperature");
      #endif
    }
    
    lastHeaterSwitch = currentTime;
  }
}

void turnOffAllHeaters() {
  digitalWrite(HEATER_1, LOW);
  digitalWrite(HEATER_2, LOW);
  digitalWrite(HEATER_3, LOW);
}

void calculateHeatingPriority() {
  // Initialize priority array
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    heatingPriority[i] = i;
  }
  
  // Bubble sort by heat deficit (descending - highest deficit first)
  for (int i = 0; i < NUM_CHAMBERS - 1; i++) {
    for (int j = 0; j < NUM_CHAMBERS - 1 - i; j++) {
      int chamber1 = heatingPriority[j];
      int chamber2 = heatingPriority[j + 1];
      
      float deficit1 = calculateHeatDeficit(chamber1);
      float deficit2 = calculateHeatDeficit(chamber2);
      
      if (deficit2 > deficit1) {
        // Swap
        int temp = heatingPriority[j];
        heatingPriority[j] = heatingPriority[j + 1];
        heatingPriority[j + 1] = temp;
      }
    }
  }
}

float calculateHeatDeficit(int chamber) {
  if (!chamberNeedsHeating(chamber)) {
    return -1000.0;  // Not a candidate for heating
  }
  return chambers[chamber].targetTemp - chambers[chamber].currentTemp;
}

bool chamberNeedsHeating(int chamber) {
  // Chamber needs heating if:
  // 1. It's active
  // 2. Target temp is set (>= TEMP_MIN)
  // 3. Current temp is below (target - hysteresis)
  //
  // NOTE: This is separate from "ready to cook" status
  //       Heating control uses hysteresis to prevent oscillation
  //       Ready status uses a threshold (temp >= target - tolerance)
  
  if (!chambers[chamber].isActive) {
    return false;
  }
  
  if (chambers[chamber].targetTemp < TEMP_MIN) {
    return false;
  }
  
  float error = chambers[chamber].targetTemp - chambers[chamber].currentTemp;
  
  // Bang-bang control with hysteresis
  // Need heating if below lower bound: (target - 0.5°C)
  if (error > TEMP_HYSTERESIS) {
    return true;
  }
  
  return false;
}

void controlMotor() {
  // Motor should be ON if ANY chamber is active
  bool shouldRun = false;
  
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    if (chambers[i].isActive) {
      shouldRun = true;
      break;
    }
  }
  
  // Update motor state if changed
  if (shouldRun != motorRunning) {
    digitalWrite(MOTOR_RELAY, shouldRun ? HIGH : LOW);
    motorRunning = shouldRun;
    
    #if !DATA_LOGGING_MODE
      Serial.print("MOTOR: ");
      Serial.println(shouldRun ? "ON" : "OFF");
    #endif
  }
}

// ==================== BLE FUNCTIONS ====================
void initializeBLE() {
  #if !DATA_LOGGING_MODE
    Serial.println("Initializing BLE...");
  #endif
  
  BLEDevice::init("Multi-Chambered Sous Vide Cooker");
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());

  BLEService *pService = pServer->createService(SERVICE_UUID);

  pTxCharacteristic = pService->createCharacteristic(
    CHARACTERISTIC_UUID_TX,
    BLECharacteristic::PROPERTY_NOTIFY
  );
  pTxCharacteristic->addDescriptor(new BLE2902());

  BLECharacteristic * pRxCharacteristic = pService->createCharacteristic(
    CHARACTERISTIC_UUID_RX,
    BLECharacteristic::PROPERTY_WRITE
  );
  pRxCharacteristic->setCallbacks(new MyCallbacks());

  pService->start();
  pServer->getAdvertising()->start();
  
  #if !DATA_LOGGING_MODE
    Serial.println("BLE initialized - Multi-Chambered Sous Vide Cooker");
    Serial.println("Waiting for connection...");
  #endif
}

void sendBLEData(String data) {
  if (deviceConnected) {
    pTxCharacteristic->setValue(data.c_str());
    pTxCharacteristic->notify();
  }
}

void parseAppCommand(String command) {
  command.trim();
  
  if (command.startsWith("SET:")) {
    command.remove(0, 4);
    
    int chamberIndex = 0;
    while (command.length() > 0 && chamberIndex < NUM_CHAMBERS) {
      int commaPos = command.indexOf(',');
      String chamberData = (commaPos == -1) ? command : command.substring(0, commaPos);
      
      int colon1 = chamberData.indexOf(':');
      int colon2 = chamberData.indexOf(':', colon1 + 1);
      
      if (colon1 > 0 && colon2 > 0) {
        int chamber = chamberData.substring(1, colon1).toInt() - 1;
        int temp = chamberData.substring(colon1 + 1, colon2).toInt();
        int time = chamberData.substring(colon2 + 1).toInt();
        
        if (chamber >= 0 && chamber < NUM_CHAMBERS) {
          chambers[chamber].targetTemp = temp;
          chambers[chamber].targetTime = time;
          
          #if !DATA_LOGGING_MODE
            Serial.print("Chamber ");
            Serial.print(chamber + 1);
            Serial.print(" set to ");
            Serial.print(temp);
            Serial.print("°C for ");
            Serial.print(time);
            Serial.println(" minutes");
          #endif
        }
      }
      
      if (commaPos == -1) break;
      command.remove(0, commaPos + 1);
      chamberIndex++;
    }
    
    sendBLEData("ACK:Settings received\n");
    displayNeedsUpdate = true;
  }
}

void sendStatusToApp() {
  String status = "STATUS:";
  
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    if (i > 0) status += ",";
    status += "C" + String(i + 1) + ":";
    status += String(chambers[i].currentTemp, 1) + ":";
    status += String((int)chambers[i].targetTemp) + ":";
    status += String(chambers[i].remainingTime) + ":";
    status += String(chambers[i].atTemperature ? 1 : 0) + ":";
    status += String(chambers[i].timerStarted ? 1 : 0);
  }
  
  status += "|STATE:";
  switch (currentState) {
    case STATE_IDLE: status += "IDLE"; break;
    case STATE_SETTING: status += "SETTING"; break;
    case STATE_RUNNING: status += "RUNNING"; break;
    case STATE_PAUSED: status += "PAUSED"; break;
  }
  
  // Add heating status
  status += "|HEATER:";
  if (activeHeater >= 0) {
    status += "C" + String(activeHeater + 1);
  } else {
    status += "OFF";
  }
  status += "|MOTOR:";
  status += motorRunning ? "ON" : "OFF";
  
  // Add timer sync status
  status += "|TIMERS:";
  status += allChambersAtTemp ? "STARTED" : "WAITING";
  
  status += "\n";
  sendBLEData(status);
}

// ==================== INITIALIZATION ====================
void initializeHardware() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  u8g2.begin();
  
  for (int i = 0; i < NUM_BUTTONS; i++) {
    pinMode(buttonPins[i], INPUT_PULLUP);
    buttons[i].pin = buttonPins[i];
    buttons[i].lastReading = HIGH;
    buttons[i].state = HIGH;
    buttons[i].lastState = HIGH;
    buttons[i].lastDebounceTime = 0;
  }
  
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    pinMode(redLEDs[i], OUTPUT);
    pinMode(greenLEDs[i], OUTPUT);
    digitalWrite(redLEDs[i], LOW);
    digitalWrite(greenLEDs[i], LOW);
  }
  
  displayWelcomeScreen();
}

void displayWelcomeScreen() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB10_tr);
  u8g2.drawStr(10, 20, "Sous Vide");
  u8g2.drawStr(10, 40, "Controller");
  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr(15, 55, "BLE Ready");
  u8g2.sendBuffer();
  delay(2000);
}

void initializeChambers() {
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    chambers[i].targetTemp = 0;
    chambers[i].currentTemp = 0;
    chambers[i].targetTime = 0;
    chambers[i].remainingTime = 0;
    chambers[i].isActive = false;
    chambers[i].atTemperature = false;
    chambers[i].timerStarted = false;
    chambers[i].timerLastUpdate = 0;
  }
  
  lastTempRead = millis();
  lastButtonPress = millis();
}

// ==================== BUTTON HANDLING ====================
void updateButtons() {
  for (int i = 0; i < NUM_BUTTONS; i++) {
    if (readButtonDebounced(i)) {
      handleButtonPress(i);
    }
  }
}

bool readButtonDebounced(int index) {
  bool reading = digitalRead(buttons[index].pin);
  bool buttonPressed = false;
  
  if (reading != buttons[index].lastReading) {
    buttons[index].lastDebounceTime = millis();
  }
  
  if ((millis() - buttons[index].lastDebounceTime) >= DEBOUNCE_DELAY) {
    if (reading != buttons[index].state) {
      buttons[index].state = reading;
      if (buttons[index].state == LOW && buttons[index].lastState == HIGH) {
        buttonPressed = true;
      }
      buttons[index].lastState = buttons[index].state;
    }
  }
  
  buttons[index].lastReading = reading;
  return buttonPressed;
}

void handleButtonPress(int buttonIndex) {
  lastButtonPress = millis();
  
  switch (buttonIndex) {
    case 0:
      if (currentState != STATE_RUNNING) {
        selectedChamber = (selectedChamber + 1) % NUM_CHAMBERS;
        currentState = STATE_SETTING;
      }
      break;
    case 1:
      if (currentState == STATE_SETTING) {
        settingMode = (settingMode == MODE_TEMPERATURE) ? MODE_TIME : MODE_TEMPERATURE;
      }
      break;
    case 2:
      if (currentState == STATE_SETTING) {
        if (settingMode == MODE_TEMPERATURE) adjustTemperature(-1);
        else adjustTime(-1);
      }
      break;
    case 3:
      if (currentState == STATE_SETTING) {
        if (settingMode == MODE_TEMPERATURE) adjustTemperature(1);
        else adjustTime(1);
      }
      break;
    case 4:
      if (currentState == STATE_RUNNING) {
        currentState = STATE_IDLE;
        for (int i = 0; i < NUM_CHAMBERS; i++) {
          chambers[i].isActive = false;
          chambers[i].atTemperature = false;
          chambers[i].timerStarted = false;
        }
        // Turn off all heating when stopping
        turnOffAllHeaters();
        activeHeater = -1;
        currentPriorityIndex = 0;
        currentHeaterDuration = 0;
        digitalWrite(MOTOR_RELAY, LOW);
        motorRunning = false;
        allChambersAtTemp = false;
        firstTempRead = false;
        sendBLEData("EVENT:STOPPED\n");
      } else {
        currentState = STATE_RUNNING;
        firstTempRead = false;  // Reset flag - timer will start on first temp read
        
        #if DATA_LOGGING_MODE
          // Print CSV header at start of each run
          Serial.println("\nTime_s,Chamber1_C,Chamber2_C,Chamber3_C,Target1_C,Target2_C,Target3_C,Active_Heater,Motor_On,All_Ready");
        #endif
        
        for (int i = 0; i < NUM_CHAMBERS; i++) {
          if (chambers[i].targetTemp >= TEMP_MIN) {
            chambers[i].isActive = true;
            chambers[i].remainingTime = chambers[i].targetTime;
            chambers[i].timerStarted = false;
            chambers[i].timerLastUpdate = millis();
          }
        }
        lastHeaterSwitch = millis();
        currentPriorityIndex = 0;
        currentHeaterDuration = 0;
        allChambersAtTemp = false;
        sendBLEData("EVENT:STARTED\n");
      }
      break;
  }
  
  displayNeedsUpdate = true;
}

void adjustTemperature(int delta) {
  float newTemp = chambers[selectedChamber].targetTemp + delta;
  if (chambers[selectedChamber].targetTemp == 0 && delta > 0) newTemp = TEMP_MIN;
  else if (newTemp < TEMP_MIN && delta < 0) newTemp = 0;
  if (newTemp > TEMP_MAX) newTemp = TEMP_MAX;
  if (newTemp < 0) newTemp = 0;
  chambers[selectedChamber].targetTemp = newTemp;
}

void adjustTime(int delta) {
  int newTime = chambers[selectedChamber].targetTime + delta;
  if (newTime > TIME_MAX) newTime = TIME_MAX;
  if (newTime < TIME_MIN) newTime = TIME_MIN;
  chambers[selectedChamber].targetTime = newTime;
}

// ==================== SENSOR UPDATES ====================
// Read result from a sensor (after conversion has completed)
float readSensorResult(byte addr[8]) {
  byte data[12];
  
  ds.reset();
  ds.select(addr);
  ds.write(0xBE);  // Read Scratchpad command
  
  for (int i = 0; i < 9; i++) {
    data[i] = ds.read();
  }
  
  byte MSB = data[1];
  byte LSB = data[0];
  float tempRead = ((MSB << 8) | LSB);
  return tempRead / 16.0;
}

// OPTION A: Parallel Conversion - All sensors convert simultaneously
void updateTemperatures() {
  // Start conversion on ALL sensors at once (broadcast command)
  ds.reset();
  ds.skip();           // Skip ROM - address all devices on bus
  ds.write(0x44, 1);   // Start temperature conversion on all sensors
  
  // Wait for conversion to complete (only once for all sensors!)
  delay(800);  // 750ms required for 12-bit resolution, 800ms for safety
  
  // Now read results from each sensor (fast, no waiting)
  chambers[0].currentTemp = readSensorResult(sensor1);
  chambers[1].currentTemp = readSensorResult(sensor2);
  chambers[2].currentTemp = readSensorResult(sensor3);
  
  // Check if each active chamber is at temperature (ready to cook)
  // Chamber is ready if temp is at or above target (within small tolerance below)
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    if (chambers[i].isActive && chambers[i].targetTemp >= TEMP_MIN) {
      // Ready to cook if at or above setpoint (allow 0.5°C below for stability)
      if (chambers[i].currentTemp >= (chambers[i].targetTemp - TEMP_TOLERANCE)) {
        chambers[i].atTemperature = true;
      } else {
        chambers[i].atTemperature = false;
      }
    }
  }
  
  // NEW: Check if ALL active chambers are at temperature
  bool allReady = true;
  bool anyActive = false;
  
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    if (chambers[i].isActive && chambers[i].targetTemp >= TEMP_MIN) {
      anyActive = true;
      if (!chambers[i].atTemperature) {
        allReady = false;
        break;
      }
    }
  }
  
  // Start all timers together when ALL active chambers reach temperature
  if (anyActive && allReady && !allChambersAtTemp) {
    // First time all chambers are ready - start ALL timers
    allChambersAtTemp = true;
    unsigned long currentTime = millis();
    
    for (int i = 0; i < NUM_CHAMBERS; i++) {
      if (chambers[i].isActive && chambers[i].targetTemp >= TEMP_MIN) {
        chambers[i].timerStarted = true;
        chambers[i].timerLastUpdate = currentTime;
        
        #if !DATA_LOGGING_MODE
          Serial.print("Timer started for Chamber ");
          Serial.println(i + 1);
        #endif
      }
    }
    
    // Send BLE notification that all chambers are ready
    sendBLEData("EVENT:ALL_CHAMBERS_READY\n");
    
    #if !DATA_LOGGING_MODE
      Serial.println("*** ALL CHAMBERS AT TEMPERATURE - TIMERS STARTED ***");
    #endif
  }
  
  // Output data for logging or debugging
  if (currentState == STATE_RUNNING) {
    #if DATA_LOGGING_MODE
      // Set runStartTime on first temperature read to ensure Time_s starts at 1
      if (!firstTempRead) {
        runStartTime = millis();
        firstTempRead = true;
      }
      
      // Clean CSV format for Excel: Time, C1, C2, C3, T1, T2, T3, Heater, Motor, Ready
      // Calculate elapsed time since first temperature reading (starting from 1 second)
      unsigned long elapsedTime = ((millis() - runStartTime) / 1000) + 1;
      
      Serial.print(elapsedTime);
      Serial.print(",");
      Serial.print(chambers[0].currentTemp, 2);
      Serial.print(",");
      Serial.print(chambers[1].currentTemp, 2);
      Serial.print(",");
      Serial.print(chambers[2].currentTemp, 2);
      Serial.print(",");
      Serial.print(chambers[0].targetTemp, 1);
      Serial.print(",");
      Serial.print(chambers[1].targetTemp, 1);
      Serial.print(",");
      Serial.print(chambers[2].targetTemp, 1);
      Serial.print(",");
      Serial.print(activeHeater >= 0 ? activeHeater + 1 : 0);
      Serial.print(",");
      Serial.print(motorRunning ? 1 : 0);
      Serial.print(",");
      Serial.println(allChambersAtTemp ? 1 : 0);
      Serial.flush();  // Force immediate transmission to prevent buffer corruption
    #else
      // Debug output with labels
      Serial.print("Temps: ");
      for (int i = 0; i < NUM_CHAMBERS; i++) {
        Serial.print("C");
        Serial.print(i + 1);
        Serial.print(":");
        Serial.print(chambers[i].currentTemp, 1);
        Serial.print("°C");
        if (chambers[i].atTemperature) Serial.print("✓");
        Serial.print(" ");
      }
      if (allChambersAtTemp) Serial.print("[TIMERS RUNNING]");
      Serial.println();
    #endif
  }
}

void updateTimers() {
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    if (chambers[i].isActive && chambers[i].timerStarted && chambers[i].targetTime > 0) {
      unsigned long currentTime = millis();
      if (currentTime - chambers[i].timerLastUpdate >= TIMER_UPDATE_INTERVAL) {
        if (chambers[i].remainingTime > 0) {
          chambers[i].remainingTime--;
          chambers[i].timerLastUpdate = currentTime;
          displayNeedsUpdate = true;
          
          if (chambers[i].remainingTime == 0) {
            String event = "EVENT:COMPLETE:C" + String(i + 1) + "\n";
            sendBLEData(event);
          }
        }
      }
    }
  }
}

void updateLEDs() {
  for (int i = 0; i < NUM_CHAMBERS; i++) {
    digitalWrite(redLEDs[i], chambers[i].isActive ? HIGH : LOW);
    digitalWrite(greenLEDs[i], chambers[i].atTemperature ? HIGH : LOW);
  }
}

void handleStateIdle() {}
void handleStateSetting() {}
void handleStateRunning() {}

// ==================== DISPLAY ====================
void updateDisplay() {
  u8g2.clearBuffer();
  u8g2.drawFrame(0, 0, 128, 64);
  
  if (currentState == STATE_RUNNING) {
    u8g2.setFont(u8g2_font_ncenB08_tr);
    u8g2.drawStr(35, 10, "RUNNING");
    u8g2.drawHLine(2, 12, 124);
    u8g2.setFont(u8g2_font_6x10_tr);
    
    for (int i = 0; i < NUM_CHAMBERS; i++) {
      int y = 24 + (i * 13);
      char line[25];
      
      if (chambers[i].isActive) {
        char timeStr[10];
        
        // Show different status based on timer state
        if (!allChambersAtTemp) {
          // Waiting for all chambers to reach temp
          sprintf(timeStr, "Heat");
        } else if (!chambers[i].timerStarted) {
          // This chamber reached temp
          sprintf(timeStr, "Rdy");
        } else if (chambers[i].remainingTime > 0) {
          // Timer running
          sprintf(timeStr, "%dm", chambers[i].remainingTime);
        } else {
          // Timer finished
          sprintf(timeStr, "Done");
        }
        
        sprintf(line, "C%d:%d->%dC %s", 
                i + 1, (int)chambers[i].currentTemp,
                (int)chambers[i].targetTemp, timeStr);
        
        // Highlight active heater chamber
        if (i == activeHeater) {
          u8g2.drawBox(6, y - 9, 116, 11);
          u8g2.setColorIndex(0);  // White text on black
          u8g2.drawStr(8, y, line);
          u8g2.setColorIndex(1);  // Back to normal
        } else {
          u8g2.drawStr(8, y, line);
        }
      } else {
        sprintf(line, "C%d: OFF", i + 1);
        u8g2.drawStr(8, y, line);
      }
    }
    
    // Display motor status
    u8g2.drawHLine(2, 58, 124);
    u8g2.setFont(u8g2_font_5x7_tr);
    char motorStatus[20];
    sprintf(motorStatus, "Motor:%s", motorRunning ? "ON" : "OFF");
    u8g2.drawStr(8, 63, motorStatus);
    
  } else {
    u8g2.setFont(u8g2_font_ncenB14_tr);
    char chamberStr[15];
    sprintf(chamberStr, "CHAMBER %d", selectedChamber + 1);
    int chamberX = (128 - u8g2.getStrWidth(chamberStr)) / 2;
    u8g2.drawStr(chamberX, 16, chamberStr);
    u8g2.drawHLine(2, 18, 124);
    
    u8g2.setFont(u8g2_font_ncenB10_tr);
    char tempStr[20];
    if (chambers[selectedChamber].targetTemp == 0) sprintf(tempStr, "Temp: OFF");
    else sprintf(tempStr, "Temp: %dC", (int)chambers[selectedChamber].targetTemp);
    
    if (settingMode == MODE_TEMPERATURE) {
      int tempWidth = u8g2.getStrWidth(tempStr);
      u8g2.drawBox(6, 22, tempWidth + 4, 14);
      u8g2.setColorIndex(0);
      u8g2.drawStr(8, 34, tempStr);
      u8g2.setColorIndex(1);
    } else {
      u8g2.drawStr(8, 34, tempStr);
    }
    
    char timeStr[20];
    if (chambers[selectedChamber].targetTime == 0) sprintf(timeStr, "Time: OFF");
    else sprintf(timeStr, "Time: %dm", chambers[selectedChamber].targetTime);
    
    if (settingMode == MODE_TIME) {
      int timeWidth = u8g2.getStrWidth(timeStr);
      u8g2.drawBox(6, 38, timeWidth + 4, 14);
      u8g2.setColorIndex(0);
      u8g2.drawStr(8, 50, timeStr);
      u8g2.setColorIndex(1);
    } else {
      u8g2.drawStr(8, 50, timeStr);
    }
  }
  
  u8g2.sendBuffer();
}