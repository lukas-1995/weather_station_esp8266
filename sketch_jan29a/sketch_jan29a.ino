#include <ThingSpeak.h>
#include <ESP8266WiFi.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include <Wire.h>
#include <BH1750.h>
#include <Adafruit_BMP280.h>
#include <DHT.h>
#include <SoftwareSerial.h>
#include <Arduino.h>

#include <Si115X.h>
Si115X groveSun;

const char* WIFI_AP_NAME = "WeatherStation-Setup";
const byte CONFIG_PIN = 2; // D4/GPIO2: GND at boot forces portal

const byte DHT_PIN = D5;
const byte RAIN_ANALOG_PIN = A0;
const byte PMS_RX_PIN = D7;
const byte PMS_TX_PIN = D6;

const bool RAIN_WET_LOW = true;
const unsigned long UPLOAD_INTERVAL_MS = 20000; // set to 60000

BH1750 bh;
Adafruit_BMP280 bmp;
DHT dht(DHT_PIN, DHT22);
SoftwareSerial pmsSerial(PMS_RX_PIN, PMS_TX_PIN);
WiFiClient client;

bool bhOK = false;
bool bmpOK = false;
bool groveOK = false;

float bhLux = 0;
float rainPercent = 0;
uint16_t groveVis = 0;
uint16_t groveIR = 0;
uint16_t pm25 = 0;
uint16_t pm10 = 0;

// BMP280: temperature and pressure
// DHT22: humidity
float bmpT = NAN;
float bmpP = NAN;
float dhtH = NAN;

bool wet = false;
unsigned long pmsTime = 0;
unsigned long lastUpload = 0;

// ThingSpeak configuration stored in LittleFS.
char thingSpeakChannel[16] = "";
char thingSpeakWriteKey[24] = "";
unsigned long ch_no = 0;

// Compact PMS7003 frame parser.
byte frame[32];
byte pos = 0;

void saveConfig() {
  File f = LittleFS.open("/config.txt", "w");
  if (!f) {
    Serial.println(F("Failed to open config file for writing"));
    return;
  }

  f.printf(
    "channel=%s\nwritekey=%s\n",
    thingSpeakChannel,
    thingSpeakWriteKey
  );

  f.close();
  Serial.println(F("Configuration saved"));
}

bool loadConfig() {
  thingSpeakChannel[0] = '\0';
  thingSpeakWriteKey[0] = '\0';

  File f = LittleFS.open("/config.txt", "r");
  if (!f) return false;

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();

    int eq = line.indexOf('=');
    if (eq < 0) continue;

    String key = line.substring(0, eq);
    String value = line.substring(eq + 1);

    if (key == "channel") {
      value.toCharArray(
        thingSpeakChannel,
        sizeof(thingSpeakChannel)
      );
    } else if (key == "writekey") {
      value.toCharArray(
        thingSpeakWriteKey,
        sizeof(thingSpeakWriteKey)
      );
    }
  }

  f.close();

  return thingSpeakChannel[0] != '\0' &&
         thingSpeakWriteKey[0] != '\0';
}

void setupConfigPortal() {
  if (!LittleFS.begin()) {
    Serial.println(F("LittleFS mount failed"));
    delay(3000);
    ESP.restart();
    return;
  }

  bool haveConfig = loadConfig();

  WiFiManagerParameter pChannel(
    "channel",
    "ThingSpeak channel number",
    thingSpeakChannel,
    sizeof(thingSpeakChannel)
  );

  WiFiManagerParameter pKey(
    "writekey",
    "ThingSpeak write API key",
    thingSpeakWriteKey,
    sizeof(thingSpeakWriteKey)
  );

  WiFiManager wm;
  wm.addParameter(&pChannel);
  wm.addParameter(&pKey);
  wm.setConfigPortalTimeout(600);

  pinMode(CONFIG_PIN, INPUT_PULLUP);

  bool forcePortal =
    (digitalRead(CONFIG_PIN) == LOW) || !haveConfig;

  bool connected = false;

  if (forcePortal) {
    Serial.println(F("Opening WiFi configuration portal"));
    connected = wm.startConfigPortal(WIFI_AP_NAME);
  } else {
    Serial.println(F("Connecting to saved WiFi"));
    connected = wm.autoConnect(WIFI_AP_NAME);
  }

  if (!connected || WiFi.status() != WL_CONNECTED) {
    Serial.println(F("WiFi connection failed"));
    delay(3000);
    ESP.restart();
    return;
  }

  // Copy values entered through the portal.
  strncpy(
    thingSpeakChannel,
    pChannel.getValue(),
    sizeof(thingSpeakChannel) - 1
  );
  thingSpeakChannel[sizeof(thingSpeakChannel) - 1] = '\0';

  strncpy(
    thingSpeakWriteKey,
    pKey.getValue(),
    sizeof(thingSpeakWriteKey) - 1
  );
  thingSpeakWriteKey[sizeof(thingSpeakWriteKey) - 1] = '\0';

  ch_no = atol(thingSpeakChannel);

  if (thingSpeakChannel[0] != '\0' &&
      thingSpeakWriteKey[0] != '\0') {
    saveConfig();
  } else {
    Serial.println(F("ThingSpeak configuration incomplete"));
  }

  Serial.print(F("WiFi connected: "));
  Serial.println(WiFi.localIP());
}

void pollPms() {
  while (pmsSerial.available()) {
    byte b = pmsSerial.read();

    if (pos == 0) {
      if (b == 0x42) frame[pos++] = b;
    } else if (pos == 1) {
      if (b == 0x4D) {
        frame[pos++] = b;
      } else {
        pos = (b == 0x42) ? 1 : 0;
      }
    } else {
      frame[pos++] = b;

      if (pos == 4 &&
          ((frame[2] << 8) | frame[3]) != 28) {
        pos = 0;
      }

      if (pos == 32) {
        uint16_t sum = 0;

        for (byte i = 0; i < 30; i++) {
          sum += frame[i];
        }

        if (sum == ((frame[30] << 8) | frame[31])) {
          pm25 = (frame[12] << 8) | frame[13];
          pm10 = (frame[14] << 8) | frame[15];
          pmsTime = millis();
        }

        pos = 0;
      }
    }
  }
}

void readSensors() {
  if (bhOK) {
    bhLux = bh.readLightLevel();
  }

  if (bmpOK) {
    bmpT = bmp.readTemperature();
    bmpP = bmp.readPressure()/100;
  }

  // DHT22 is now used for humidity only.
  dhtH = dht.readHumidity();

  if (groveOK) {
    groveVis = groveSun.ReadVisible();
    groveIR = groveSun.ReadIR();
  }

  int rainRaw = analogRead(RAIN_ANALOG_PIN);
  rainPercent = 100.0 * (1 - rainRaw / 1024.0);
}

void uploadThingSpeak() {
  if (WiFi.status() != WL_CONNECTED ||
      ch_no == 0 ||
      thingSpeakWriteKey[0] == '\0' ||
      !bhOK || bhLux < 0 || isnan(bhLux) ||
      !bmpOK || isnan(bmpT) || isnan(bmpP) ||
      !groveOK ||
      !pmsTime || millis() - pmsTime > 10000 ||
      isnan(dhtH)) {
    return;
  }

  // Requested ThingSpeak field order.
  ThingSpeak.setField(1, bmpT);        // BMP280 temperature
  ThingSpeak.setField(2, bmpP);        // BMP280 pressure
  ThingSpeak.setField(3, dhtH);        // DHT22 humidity
  ThingSpeak.setField(4, rainPercent); // Rain Percentage
  ThingSpeak.setField(5, bhLux);       // BH1750 lux
  ThingSpeak.setField(6, groveIR);    // Grove sunlight
  ThingSpeak.setField(7, pm25);        // PM2.5
  ThingSpeak.setField(8, pm10);        // PM10

  int status = ThingSpeak.writeFields(
    ch_no,
    thingSpeakWriteKey
  );

  if (status != 200) {
    Serial.print(F("ThingSpeak write failed: "));
    Serial.println(status);
  } else {
    Serial.println(F("ThingSpeak update sent"));
  }
}

void setup() {
  Serial.begin(115200);

  // WiFi and ThingSpeak configuration first.
  setupConfigPortal();
  ThingSpeak.begin(client);

  // Then initialize sensors.
  Wire.begin(D2, D1);

  dht.begin();

  bhOK = bh.begin();       // Default address 0x23
  bmpOK = bmp.begin(0x76);
  groveOK = groveSun.Begin();

  pmsSerial.begin(9600);
}

void loop() {
  pollPms();

  static unsigned long lastWifi = 0;

  if (WiFi.status() != WL_CONNECTED &&
      millis() - lastWifi > 10000) {
    lastWifi = millis();
    WiFi.reconnect();
  }

  if (millis() - lastUpload >= UPLOAD_INTERVAL_MS) {
    lastUpload = millis();
    readSensors();
    uploadThingSpeak();
  }
}