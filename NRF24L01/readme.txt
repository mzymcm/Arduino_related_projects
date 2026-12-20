NRF24L01：芯片朝上，天线朝上，引脚在下。

       上排（从左到右）
    ┌─────────────────────────┐
    │ VCC   CSN   MOSI   IRQ  │
    │  │     │      │     │   │
    └──┼─────┼──────┼─────┼───┘
       │     │      │     │
    ┌──┼─────┼──────┼─────┼───┐
    │ GND   CE    SCK    MISO │
    │  │     │      │      │  │
    └──┼─────┼──────┼──────┼──┘
       下排（从左到右）

Pico 对应连接：
nRF24L01 引脚		Pico 引脚
VCC			3V3 (物理 Pin 36)
GND			GND (物理 Pin 38 等)
SCK			GP18
MOSI			GP19
MISO			GP16
CSN			GP17 (或任意空闲 GPIO)
CE			GP20 (或任意空闲 GPIO)


NRF24L01：VCC	CSN	MOSI	IRQ
Pico           ：3V3	GP17	GP19	不接

NRF24L01：GND	CE	SCK	MISO
Pico           ：GND	GP20	GP18	GP16














===================示例代码=====================


#include <SPI.h>
#include <RF24.h>
#include <string.h>

#define CE_PIN   20
#define CSN_PIN  17

RF24 radio(CE_PIN, CSN_PIN, 1000000);

const int NUM_CH = 126;
const unsigned int DWELL_US = 190;   // 必须 >=170us 让 RPD 更新
const unsigned long REPORT_MS = 3000;

// 统计数组
uint8_t  hitNow[NUM_CH];
uint16_t idleHits[NUM_CH];
uint16_t moveHits[NUM_CH];
uint16_t idleSweeps = 0;
uint16_t moveSweeps = 0;
uint16_t burstTransitions[NUM_CH];
uint16_t firstMotionHits[NUM_CH];
uint16_t allTimeHits[NUM_CH];
uint32_t allTimeSweeps = 0;

// 捕包统计
uint16_t packetCount[NUM_CH];
uint32_t lastPacketMs = 0;
uint32_t packetIntervalCount[NUM_CH][8];
uint32_t lastHitTime[NUM_CH];

// 干扰标记
bool wifiMask[NUM_CH];
bool bleMask[NUM_CH];

// 常见地址
const uint64_t commonAddr[6] = {
  0xAAAAAAAAAAULL,
  0xAAAAAAAAABULL,
  0xE7E7E7E7E7ULL,
  0x0000000000ULL,
  0x1234567890ULL,
  0x55AAAA55AAULL
};

void clearMasks() {
  memset(wifiMask, 0, sizeof(wifiMask));
  memset(bleMask, 0, sizeof(bleMask));
}

void clearMotionStats() {
  memset(idleHits, 0, sizeof(idleHits));
  memset(moveHits, 0, sizeof(moveHits));
  memset(burstTransitions, 0, sizeof(burstTransitions));
  memset(firstMotionHits, 0, sizeof(firstMotionHits));
  idleSweeps = 0;
  moveSweeps = 0;
}

void printPacket(int ch, uint8_t *buf, uint8_t len) {
  Serial.print("[PKT] ch=");
  Serial.print(ch);
  Serial.print(" ");
  Serial.print(2400 + ch);
  Serial.print("MHz len=");
  Serial.print(len);
  Serial.print(" HEX: ");
  for (int i = 0; i < len; i++) {
    if (buf[i] < 0x10) Serial.print("0");
    Serial.print(buf[i], HEX);
    Serial.print(" ");
  }
  Serial.println();
}

// 单轮全频扫描。recordMotion=true 时记录运动窗口
void sweepOnce(bool recordIdle, bool recordMotion, bool firstMotionPart) {
  for (int ch = 0; ch < NUM_CH; ch++) {
    radio.setChannel(ch);
    delayMicroseconds(DWELL_US);

    bool hit = radio.testRPD() || radio.testCarrier();
    hitNow[ch] = hit ? 1 : 0;

    if (hit) {
      allTimeHits[ch]++;
      if (recordIdle) idleHits[ch]++;
      if (recordMotion) {
        moveHits[ch]++;
        if (firstMotionPart) firstMotionHits[ch]++;
      }
    }

    // 检测突发跃迁
    static uint8_t prevHit[NUM_CH];
    if (hit && !prevHit[ch] && recordMotion) {
      burstTransitions[ch]++;
    }
    prevHit[ch] = hit ? 1 : 0;

    // 尝试读取有效包，同时防止 FIFO 溢出
    if (radio.available()) {
      uint8_t len = radio.getDynamicPayloadSize();
      if (len == 0 || len > 32) len = 32;
      uint8_t buf[32];
      memset(buf, 0, sizeof(buf));
      radio.read(buf, len);
      packetCount[ch]++;
      printPacket(ch, buf, len);
    }
  }
  allTimeSweeps++;
}

// 自动识别宽带连续簇和 BLE 固定峰
void classifyInterference() {
  clearMasks();
  if (allTimeSweeps == 0) return;

  float rate[NUM_CH];
  for (int i = 0; i < NUM_CH; i++) {
    rate[i] = (float)allTimeHits[i] / (float)allTimeSweeps;
  }

  // Wi-Fi 类连续簇：连续 >=4 个信道占空比 >=0.45
  int start = -1;
  for (int ch = 0; ch <= NUM_CH; ch++) {
    bool hot = false;
    if (ch < NUM_CH) hot = rate[ch] >= 0.45f;

    if (hot && start < 0) {
      start = ch;
    } else if (!hot && start >= 0) {
      int end = ch - 1;
      int width = end - start + 1;
      if (width >= 4) {
        for (int k = start; k <= end; k++) wifiMask[k] = true;
      }
      start = -1;
    }
  }

  // BLE 常见广播信道 2402/2426/2480MHz => ch2/26/80 附近
  const int bleCenters[3] = {2, 26, 80};
  for (int b = 0; b < 3; b++) {
    int c = bleCenters[b];
    for (int d = -2; d <= 2; d++) {
      int ch = c + d;
      if (ch >= 0 && ch < NUM_CH) {
        if (rate[ch] >= 0.25f && !wifiMask[ch]) {
          bleMask[ch] = true;
        }
      }
    }
  }
}

void printInterferenceSummary() {
  classifyInterference();

  int wifiCnt = 0, bleCnt = 0;
  for (int i = 0; i < NUM_CH; i++) {
    if (wifiMask[i]) wifiCnt++;
    if (bleMask[i]) bleCnt++;
  }

  Serial.print("[背景] Wi-Fi疑似占用信道数=");
  Serial.print(wifiCnt);
  Serial.print("  BLE疑似=");
  Serial.println(bleCnt);
}

// 静止校准
void calibrateIdle() {
  Serial.println(">> 静止校准：请保持鼠标不动 3 秒...");
  memset(idleHits, 0, sizeof(idleHits));
  idleSweeps = 0;

  unsigned long t0 = millis();
  while (millis() - t0 < 3000) {
    sweepOnce(true, false, false);
    idleSweeps++;
  }
  Serial.print("静止校准完成，轮数=");
  Serial.println(idleSweeps);
}

// 运动同步分析
void runMotionSync() {
  Serial.println(">> 准备运动同步测试");
  Serial.println(">> 先保持静止 1 秒...");
  clearMotionStats();

  unsigned long t0 = millis();
  while (millis() - t0 < 1000) {
    sweepOnce(true, false, false);
    idleSweeps++;
  }

  Serial.println(">> 现在立即连续快速画圈/点击鼠标 6 秒！");
  t0 = millis();

  while (millis() - t0 < 6000) {
    bool firstPart = (millis() - t0 < 250);
    sweepOnce(false, true, firstPart);
    moveSweeps++;
  }

  Serial.print("运动窗口轮数=");
  Serial.println(moveSweeps);

  classifyInterference();

  // 计算评分
  struct Score {
    int ch;
    float score;
    float idleRate;
    float moveRate;
    float delta;
    uint16_t bursts;
    bool isWifi;
    bool isBle;
  };
  Score top[10];
  for (int i = 0; i < 10; i++) {
    top[i].score = -1e9f;
    top[i].ch = -1;
  }

  for (int ch = 0; ch < NUM_CH; ch++) {
    float ir = idleSweeps ? (float)idleHits[ch] / idleSweeps : 0.0f;
    float mr = moveSweeps ? (float)moveHits[ch] / moveSweeps : 0.0f;
    float delta = mr - ir;

    float firstBoost = 0.0f;
    if (moveSweeps > 0) {
      float firstRate = (float)firstMotionHits[ch] / (moveSweeps * 0.041f + 1.0f);
      firstBoost = firstRate * 0.15f;
    }

    float burstFactor = (float)burstTransitions[ch] / (moveSweeps ? moveSweeps : 1);

    float score = delta * 100.0f + burstFactor * 20.0f + firstBoost * 100.0f;

    // 宽带 Wi-Fi 强力惩罚，除非增量巨大
    if (wifiMask[ch] && delta < 0.35f) score *= 0.05f;
    if (bleMask[ch]) score *= 0.25f;

    // 插入 Top10
    for (int k = 0; k < 10; k++) {
      if (score > top[k].score) {
        for (int j = 9; j > k; j--) top[j] = top[j - 1];
        top[k].ch = ch;
        top[k].score = score;
        top[k].idleRate = ir;
        top[k].moveRate = mr;
        top[k].delta = delta;
        top[k].bursts = burstTransitions[ch];
        top[k].isWifi = wifiMask[ch];
        top[k].isBle = bleMask[ch];
        break;
      }
    }
  }

  Serial.println("===== 运动同步候选信道 Top10 =====");
  for (int i = 0; i < 10; i++) {
    if (top[i].ch < 0) break;
    Serial.print("#");
    Serial.print(i + 1);
    Serial.print(" ch");
    Serial.print(top[i].ch);
    Serial.print(" ");
    Serial.print(2400 + top[i].ch);
    Serial.print("MHz  idle=");
    Serial.print(top[i].idleRate * 100.0f, 1);
    Serial.print("% move=");
    Serial.print(top[i].moveRate * 100.0f, 1);
    Serial.print("% delta=");
    Serial.print(top[i].delta * 100.0f, 1);
    Serial.print("% bursts=");
    Serial.print(top[i].bursts);
    Serial.print(" score=");
    Serial.print(top[i].score, 1);
    if (top[i].isWifi) Serial.print(" [WiFi掩码]");
    if (top[i].isBle) Serial.print(" [BLE掩码]");
    Serial.println();
  }
}

// 多模式协议瀑布猎取
void huntPackets() {
  Serial.println(">> 多模式瀑布猎取：先扫全信道 + 常见地址/速率/CRC");

  const rf24_datarate_e rates[3] = {RF24_250KBPS, RF24_1MBPS, RF24_2MBPS};
  const char* rateName[3] = {"250k", "1M", "2M"};
  const rf24_crclength_e crcs[3] = {RF24_CRC_DISABLED, RF24_CRC_8, RF24_CRC_16};
  const char* crcName[3] = {"CRCoff", "CRC8", "CRC16"};

  radio.setAutoAck(false);
  radio.setAddressWidth(5);
  radio.setPayloadSize(32);
  radio.enableDynamicPayloads();
  radio.setPALevel(RF24_PA_LOW);

  for (int r = 0; r < 3; r++) {
    radio.setDataRate(rates[r]);

    for (int c = 0; c < 3; c++) {
      radio.setCRCLength(crcs[c]);

      for (int a = 0; a < 6; a++) {
        for (int p = 0; p < 6; p++) {
          radio.openReadingPipe(p, commonAddr[a]);
        }
        radio.startListening();

        Serial.print("模式 ");
        Serial.print(rateName[r]);
        Serial.print("/");
        Serial.print(crcName[c]);
        Serial.print(" 地址#");
        Serial.println(a);

        unsigned long t0 = millis();
        while (millis() - t0 < 400) {
          for (int ch = 0; ch < NUM_CH; ch++) {
            radio.setChannel(ch);
            delayMicroseconds(300);

            if (radio.available()) {
              uint8_t len = radio.getDynamicPayloadSize();
              if (len == 0 || len > 32) len = 32;
              uint8_t buf[32];
              memset(buf, 0, sizeof(buf));
              radio.read(buf, len);

              Serial.print("!!! 捕获 !!! ");
              Serial.print(rateName[r]);
              Serial.print("/");
              Serial.print(crcName[c]);
              Serial.print(" 地址#");
              Serial.print(a);
              Serial.print(" ");
              printPacket(ch, buf, len);
            }
          }
        }
      }
    }
  }

  Serial.println(">> 瀑布猎取结束。若没有任何 PKT，说明地址/协议不匹配或加密。");
}

void handleSerial() {
  if (!Serial.available()) return;
  char c = Serial.read();
  if (c >= 'a' && c <= 'z') c -= 32;

  switch (c) {
    case 'C':
      calibrateIdle();
      break;
    case 'M':
      runMotionSync();
      break;
    case 'H':
      huntPackets();
      break;
    case 'I':
      printInterferenceSummary();
      break;
    case 'R':
      memset(allTimeHits, 0, sizeof(allTimeHits));
      memset(packetCount, 0, sizeof(packetCount));
      allTimeSweeps = 0;
      Serial.println("全局统计已清零");
      break;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);

  Serial.println("\n=== nRF24L01 五层时频猎取器 ===");
  Serial.println("接线: CE=GP20 CSN=GP17 SCK=GP18 MOSI=GP19 MISO=GP16 VCC=3V3");

  SPI.begin();

  if (!radio.begin()) {
    Serial.println("ERROR: radio.begin 失败");
    while (1) {}
  }
  if (!radio.isChipConnected()) {
    Serial.println("ERROR: 芯片未连接");
    while (1) {}
  }

  radio.setAutoAck(false);
  radio.setAddressWidth(5);
  radio.setPayloadSize(32);
  radio.enableDynamicPayloads();
  radio.setCRCLength(RF24_CRC_DISABLED);
  radio.setPALevel(RF24_PA_LOW);
  radio.setDataRate(RF24_1MBPS);

  for (int p = 0; p < 6; p++) {
    radio.openReadingPipe(p, commonAddr[p]);
  }

  // 关键：只调用一次 startListening，之后只改信道，不反复 start/stop
  radio.startListening();

  Serial.println("命令：");
  Serial.println("  C = 静止校准 3 秒");
  Serial.println("  M = 人机运动同步测试 6 秒");
  Serial.println("  H = 多模式瀑布猎包");
  Serial.println("  I = 干扰簇摘要");
  Serial.println("  R = 清零全局统计");
  Serial.println();

  calibrateIdle();
}

void loop() {
  handleSerial();

  // 后台常驻快速扫描
  sweepOnce(false, false, false);

  static unsigned long lastReport = 0;
  if (millis() - lastReport >= REPORT_MS) {
    lastReport = millis();

    classifyInterference();
    printInterferenceSummary();

    // 简要输出全局热点
    Serial.print("[全局轮数] ");
    Serial.println(allTimeSweeps);

    // 找全局 Top3，忽略宽 WiFi 簇
    for (int rank = 0; rank < 3; rank++) {
      int best = -1;
      float bestVal = -1;
      for (int ch = 0; ch < NUM_CH; ch++) {
        if (wifiMask[ch] && rank == 0) continue;
        float rate = allTimeSweeps ? (float)allTimeHits[ch] / allTimeSweeps : 0;
        if (rate > bestVal) {
          bestVal = rate;
          best = ch;
        }
      }
      if (best >= 0 && bestVal > 0.01f) {
        Serial.print("  热点 ch");
        Serial.print(best);
        Serial.print(" 占空比=");
        Serial.print(bestVal * 100.0f, 1);
        Serial.print("%");
        if (packetCount[best]) {
          Serial.print(" 包=");
          Serial.print(packetCount[best]);
        }
        Serial.println();
      }
    }
  }
}