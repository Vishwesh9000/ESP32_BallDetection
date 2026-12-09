#include <ESP32ControlLogix.h>

// 1. Network & PLC Settings
const IPAddress LOCAL_IP(192, 168, 2, 50);
const IPAddress LOCAL_GATEWAY(192, 168, 2, 1);
const IPAddress LOCAL_SUBNET(255, 255, 255, 0);
const IPAddress LOCAL_DNS(192, 168, 2, 1);

const IPAddress TARGET_IP(192, 168, 2, 4);
constexpr uint16_t TARGET_PORT = 44818;
constexpr uint8_t CPU_SLOT = 0;

constexpr uint32_t CONNECT_TIMEOUT_MS = 5000;
constexpr uint32_t SESSION_TIMEOUT_MS = 5000;
constexpr uint32_t MESSAGE_TIMEOUT_MS = 5000;
constexpr uint32_t POLL_INTERVAL_MS = 200;  // Poll rate in ms

// 2. Tags to Continuously Read
const char* TAG_LIST[] = {
  "RedBallA",    // Index 0
  "RedBallB",    // Index 1
  "BlackBallA",  // Index 2
  "BlackBallB",  // Index 3
  "BoxIsA",     // Index 4
  "BoxIsPass"
};
constexpr size_t NUM_TAGS = sizeof(TAG_LIST) / sizeof(TAG_LIST[0]);

// =========================================================================
// Background PLC Manager Class (Hides all state machine & FreeRTOS logic)
// =========================================================================
class SimplePLC {
public:
  struct TagValue {
    uint8_t type = 0;
    bool asBool = false;
    int32_t asInt = 0;
    float asFloat = 0.0f;
    bool valid = false;
  };

  void begin() {
    dataMutex = xSemaphoreCreateMutex();
    writeDoneSem = xSemaphoreCreateBinary();

    cfg.ip = LOCAL_IP;
    cfg.gateway = LOCAL_GATEWAY;
    cfg.subnet = LOCAL_SUBNET;
    cfg.dns = LOCAL_DNS;
    cfg.sck = 32;
    cfg.miso = 12;
    cfg.mosi = 13;
    cfg.cs = 33;
    cfg.irq = -1;
    cfg.rst = -1;

    // Do NOT call eth.begin(cfg) here! Let Core 0 initialize SPI inside runTask().
    xTaskCreatePinnedToCore(taskTrampoline, "PLCTask", 8192, this, 1, nullptr, 0);
  }

  // --- Read Getters (Thread-safe, instant) ---
  bool isConnected() {
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    bool c = connected;
    xSemaphoreGive(dataMutex);
    return c;
  }

  bool getBool(size_t index) {
    if (index >= NUM_TAGS) return false;
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    bool v = values[index].asBool;
    xSemaphoreGive(dataMutex);
    return v;
  }

  int32_t getInt(size_t index) {
    if (index >= NUM_TAGS) return 0;
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    int32_t v = values[index].asInt;
    xSemaphoreGive(dataMutex);
    return v;
  }

  float getFloat(size_t index) {
    if (index >= NUM_TAGS) return 0.0f;
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    float v = values[index].asFloat;
    xSemaphoreGive(dataMutex);
    return v;
  }

  // --- Blocking Write Functions (Returns true if PLC acknowledged write) ---
  bool write(const char* tagName, bool val) {
    uint8_t buf[1] = { static_cast<uint8_t>(val ? 0x01 : 0x00) };
    return queueWriteAndWait(tagName, 0x00C1, buf, 1);
  }

  bool writeInt16(const char* tagName, int16_t val) {
    uint8_t buf[2];
    clx::putU16(buf, uint16_t(val));
    return queueWriteAndWait(tagName, 0x00C3, buf, 2);
  }

  bool write(const char* tagName, int32_t val) {
    uint8_t buf[4];
    clx::putU32(buf, uint32_t(val));
    return queueWriteAndWait(tagName, 0x00C4, buf, 4);
  }

  bool write(const char* tagName, float val) {
    uint8_t buf[4];
    memcpy(buf, &val, 4);
    return queueWriteAndWait(tagName, 0x00CA, buf, 4);
  }

private:
  enum class Phase : uint8_t { WaitEthernet,
                               Connect,
                               OpenSession,
                               IdleWait,
                               SendRead,
                               WaitRead,
                               WaitWrite };

  clx::Client eth;
  clx::Client::Config cfg;
  clx::TcpConnection conn;
  clx::Session session;
  clx::ExplicitMessage msg;

  Phase phase = Phase::WaitEthernet;
  size_t tagIndex = 0;
  uint32_t lastPollMs = 0;
  bool connected = false;
  TagValue values[NUM_TAGS];

  SemaphoreHandle_t dataMutex;
  SemaphoreHandle_t writeDoneSem;

  // Write request mailbox
  volatile bool writePending = false;
  const char* writeTagName = nullptr;
  uint16_t writeCipType = 0;
  uint8_t writeRawBytes[4];
  size_t writeRawLen = 0;
  volatile bool writeSuccess = false;

  bool queueWriteAndWait(const char* tagName, uint16_t cipType, const uint8_t* raw, size_t len) {
    if (!isConnected()) return false;

    // Clear any stale semaphore signal
    xSemaphoreTake(writeDoneSem, 0);

    xSemaphoreTake(dataMutex, portMAX_DELAY);
    writeTagName = tagName;
    writeCipType = cipType;
    memcpy(writeRawBytes, raw, len);
    writeRawLen = len;
    writeSuccess = false;
    writePending = true;
    xSemaphoreGive(dataMutex);

    // Block here until Core 0 finishes the CIP Write transaction
    if (xSemaphoreTake(writeDoneSem, pdMS_TO_TICKS(MESSAGE_TIMEOUT_MS + 1000)) == pdTRUE) {
      return writeSuccess;
    }
    writePending = false;
    return false;
  }

  static void taskTrampoline(void* arg) {
    static_cast<SimplePLC*>(arg)->runTask();
  }

  void setConnected(bool state) {
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    connected = state;
    xSemaphoreGive(dataMutex);
  }

  void parseAndStore(size_t idx, const uint8_t* data, size_t len) {
    if (len < 2) return;
    uint16_t code = clx::getU16(data);
    const uint8_t* v = data + 2;
    size_t n = len - 2;

    xSemaphoreTake(dataMutex, portMAX_DELAY);
    values[idx].type = code & 0xFF;
    values[idx].valid = true;

    switch (code & 0xFF) {
      case 0xC1:  // BOOL
        values[idx].asBool = (n >= 1 && v[0] != 0);
        values[idx].asInt = values[idx].asBool ? 1 : 0;
        break;
      case 0xC3:  // INT
        values[idx].asInt = (n >= 2) ? int16_t(clx::getU16(v)) : 0;
        break;
      case 0xC4:  // DINT
        values[idx].asInt = (n >= 4) ? int32_t(clx::getU32(v)) : 0;
        break;
      case 0xCA:  // REAL
        if (n >= 4) memcpy(&values[idx].asFloat, v, 4);
        break;
    }
    xSemaphoreGive(dataMutex);
  }

    void runTask() {
    // Initialize W5500 SPI on Core 0 (same core that runs eth.poll())
    clx::Status initSt = eth.begin(cfg);
    Serial.printf("[PLC] Client::begin() -> %s\n", clx::statusString(initSt));

    for (;;) {
      switch (phase) {
        case Phase::WaitEthernet: {
          setConnected(false);
          clx::Status st = eth.poll();
          if (st == clx::Status::Ok) {
            Serial.printf("[PLC] W5500 IP: %s\n", eth.localIP().toString().c_str());
            conn.connect(TARGET_IP, TARGET_PORT, CONNECT_TIMEOUT_MS);
            phase = Phase::Connect;
          } else if (st == clx::Status::Error) {
            Serial.println("[PLC] Ethernet error, retrying...");
            vTaskDelay(pdMS_TO_TICKS(500));
            eth.begin(cfg);
          }
          break;
        }

        case Phase::Connect: {
          clx::Status st = conn.poll();
          if (st == clx::Status::Ok) {
            Serial.println("[PLC] TCP connected, opening CIP session...");
            session.open(conn, SESSION_TIMEOUT_MS);
            phase = Phase::OpenSession;
          } else if (st == clx::Status::Timeout || st == clx::Status::Error) {
            Serial.printf("[PLC] TCP connect failed: %s\n", clx::statusString(st));
            conn.close();
            vTaskDelay(pdMS_TO_TICKS(1000));
            conn.connect(TARGET_IP, TARGET_PORT, CONNECT_TIMEOUT_MS);
          }
          break;
        }

        case Phase::OpenSession: {
          clx::Status st = session.poll();
          if (st == clx::Status::Ok) {
            Serial.println("[PLC] CIP Session registered!");
            setConnected(true);
            tagIndex = 0;
            phase = Phase::SendRead;
          } else if (st == clx::Status::Timeout || st == clx::Status::Error) {
            Serial.printf("[PLC] Session failed: %s\n", clx::statusString(st));
            session.abort();
            conn.close();
            phase = Phase::WaitEthernet;
          }
          break;
        }
        case Phase::IdleWait:
          {
            if (writePending) {
              startPendingWrite();
              break;
            }
            if (millis() - lastPollMs >= POLL_INTERVAL_MS) {
              tagIndex = 0;
              phase = Phase::SendRead;
            }
            break;
          }

        case Phase::SendRead:
          {
            // Prioritize writes between tag reads so .write() feels instantaneous
            if (writePending) {
              startPendingWrite();
              break;
            }
            if (tagIndex >= NUM_TAGS) {
              lastPollMs = millis();
              phase = Phase::IdleWait;
              break;
            }
            uint8_t path[64];
            size_t pl = clx::appendSymbolic(path, TAG_LIST[tagIndex]);
            uint8_t count[2];
            clx::putU16(count, 1);

            clx::Status st = msg.sendRouted(conn, session.handle(), CPU_SLOT,
                                            static_cast<uint8_t>(clx::TagService::Read),
                                            path, pl, count, sizeof(count), MESSAGE_TIMEOUT_MS);
            if (st == clx::Status::Pending) {
              phase = Phase::WaitRead;
            } else {
              tagIndex++;
            }
            break;
          }

        case Phase::WaitRead:
          {
            clx::Status st = msg.poll();
            if (st == clx::Status::Pending) break;

            if (st == clx::Status::Ok && msg.resultCode() == 0x00) {
              parseAndStore(tagIndex, msg.data(), msg.dataLength());
              tagIndex++;
              phase = Phase::SendRead;
            } else if (st == clx::Status::Timeout || st == clx::Status::Error) {
              session.abort();
              conn.close();
              phase = Phase::WaitEthernet;
            } else {
              Serial.printf("[PLC] Read error on %s: %s (CIP 0x%02X)\n",
                          TAG_LIST[tagIndex], clx::statusString(st), msg.resultCode());
                tagIndex++;
                phase = Phase::SendRead;
            }
            break;
          }

                case Phase::WaitWrite:
          {
            clx::Status st = msg.poll();
            if (st == clx::Status::Pending) break;

            writeSuccess = (st == clx::Status::Ok && msg.resultCode() == 0x00);
            if (!writeSuccess) {
              Serial.printf("[PLC] WRITE FAILED on '%s': Status=%s, CIP=0x%02X\n",
                            writeTagName, clx::statusString(st), msg.resultCode());
            } else {
              Serial.printf("[PLC] WRITE OK on '%s'\n", writeTagName);
            }

            writePending = false;
            xSemaphoreGive(writeDoneSem);  // Unblock the caller in loop()

            if (st == clx::Status::Timeout || st == clx::Status::Error) {
              session.abort();
              conn.close();
              phase = Phase::WaitEthernet;
            } else {
              phase = Phase::SendRead;  // Resume reading tags
            }
            break;
          }
      }
      vTaskDelay(pdMS_TO_TICKS(1));  // Yield to FreeRTOS watchdog
    }
  }

  void startPendingWrite() {
    uint8_t path[64];
    size_t pl = clx::appendSymbolic(path, writeTagName);

    uint8_t payload[8];
    clx::putU16(payload + 0, writeCipType);
    clx::putU16(payload + 2, 1);
    memcpy(payload + 4, writeRawBytes, writeRawLen);

    clx::Status st = msg.sendRouted(conn, session.handle(), CPU_SLOT,
                                    static_cast<uint8_t>(clx::TagService::Write),
                                    path, pl, payload, 4 + writeRawLen, MESSAGE_TIMEOUT_MS);
    if (st == clx::Status::Pending) {
      phase = Phase::WaitWrite;
    } else {
      Serial.printf("[PLC] WRITE QUEUE FAILED on '%s': Status=%s\n",
                    writeTagName, clx::statusString(st));
      writeSuccess = false;
      writePending = false;
      xSemaphoreGive(writeDoneSem);
    }
  }
};
// =========================================================================
// Your Clean Main Code
// =========================================================================
SimplePLC plc;
void setup_ex() {
  Serial.begin(115200);
  plc.begin();  // Starts Ethernet & PLC polling in the background!
}
void loop_ex() {
  if (!plc.isConnected()) {
    Serial.println("Waiting for PLC connection...");
    delay(500);
    return;
  }
  // 1. Read values anytime using the index from TAG_LIST
  int redA = plc.getInt(0);    // "RedBallA"
  int redB = plc.getInt(1);    // "RedBallB"
  int blackA = plc.getInt(2);  // "BlackBallA"
  int blackB = plc.getInt(3);  // "BlackBallB"
  bool boxIsA = plc.getBool(4);    // "BoxIsA"
  bool boxIsPass = plc.getBool(5);
  Serial.printf("RedA:%d RedB:%d BlackA:%d BlackB:%d BoxIsA:%d, BoxIsPass: %d\n",
                redA, redB, blackA, blackB, boxIsA, boxIsPass);
  // 2. Write values using simple blocking calls!
  // C++ function overloading picks BOOL, DINT (int32_t), or REAL (float) automatically:
  //
  static bool passValue = false;
  if (Serial.available() > 0) {
    char c = Serial.read();
    if (c=='p') {
      Serial.println("Setting passValue to true");
      passValue = true;
      bool ok = plc.write("BoxIsPass", passValue);
    }
    else if (c == 'f') {
      Serial.println("Setting passValue to false");
      passValue = false;
      bool ok = plc.write("BoxIsPass", passValue);
    }

  }
  static int32_t i = 0;
  i = (i+1) % 5;
  bool ok3 = plc.write("RedBallA", i);
  delay(1000);
  // bool ok = plc.write("SomeDintTag", (int32_t)123);
  // bool ok = plc.write("SomeFloatTag", 45.67f);
  delay(500);
}