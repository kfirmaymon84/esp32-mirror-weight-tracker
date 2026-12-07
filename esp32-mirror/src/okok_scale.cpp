#include "okok_scale.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <math.h>
#include <string.h>

namespace {

OkokScale::WeightCallback s_weightCb;
OkokScale::StatusCallback s_statusCb;
volatile uint32_t s_heartbeat = 0;
char s_mac[18] = "";               // learned scale MAC (lowercase), "" = any

// Weigh-in state, shared by the NimBLE host task (onResult) and the scan task
// (idle timeout) — guarded by s_lock.
SemaphoreHandle_t s_lock = nullptr;
bool s_inSession = false;          // scale is broadcasting a weigh-in
bool s_emitted = false;            // final reading already reported for this stand
float s_emittedKg = 0;
uint32_t s_lastPktMs = 0;
uint32_t s_lastLiveMs = 0;
float s_lastLiveKg = -1;
float s_lastFinalKg = 0;           // last reported final weight + when (echo filter)
uint32_t s_lastFinalMs = 0;

// Pairing: every scale heard (any MAC), so the user can pick theirs.
const int NEARBY_MAX = 8;
OkokScale::Nearby s_nearby[NEARBY_MAX];
int s_nNearby = 0;
volatile bool s_pairing = false;    // picker open: report no weights

// CF632: the scan callback asks the scan task to connect (onResult must not block).
volatile bool s_cfWanted = false;
NimBLEAddress s_cfAddr;
char s_cfMac[18] = "";
uint32_t s_cfRetryAfter = 0;       // millis(): no new connection before this
// The CF632 advertises while asleep too (about once a second, display dark),
// and much faster (about every 0.1 s) once someone steps on it. Connect only
// when it is awake: CF_AWAKE_N + 1 adverts within CF_AWAKE_MS. Otherwise the
// mirror would keep a sleeping scale busy (and away from its phone app).
const int CF_AWAKE_N = 3;
const uint32_t CF_AWAKE_MS = 1000;
uint32_t s_cfAdvMs[CF_AWAKE_N] = {};
int s_cfAdvI = 0;
uint8_t s_profile[8] = {0xFE, 0x01, 1, 1, 170, 35, 0x01, 0};   // FE 01 sex act height age unit xor

void noteNearby(const char *mac, int rssi, float kg, bool body) {   // s_lock held
  int slot = -1, oldest = 0;
  for (int i = 0; i < s_nNearby; i++) {
    if (strcmp(s_nearby[i].mac, mac) == 0) { slot = i; break; }
    if (s_nearby[i].seenMs < s_nearby[oldest].seenMs) oldest = i;
  }
  if (slot < 0) slot = s_nNearby < NEARBY_MAX ? s_nNearby++ : oldest;
  OkokScale::Nearby &n = s_nearby[slot];
  strncpy(n.mac, mac, sizeof(n.mac) - 1);
  n.mac[sizeof(n.mac) - 1] = 0;
  n.rssi = rssi;
  n.kg = kg;
  n.body = body;
  n.seenMs = millis();
}

const uint32_t SESSION_IDLE_MS = 5000;  // no packet this long -> weigh-in over
const uint32_t ECHO_MS = 30000;         // locked value re-broadcast after a stand
const float STEP_OFF_FRACTION = 0.5f;   // live weight below half -> stepped off
const float MIN_KG = 1.0f;              // ignore an empty / near-empty platform
const uint32_t LIVE_MIN_GAP_MS = 150;   // throttle live updates

void status(const char *s) {
  if (s_statusCb) s_statusCb(s);
}

void learn(const char *mac) {          // s_lock held
  if (s_mac[0]) return;
  strncpy(s_mac, mac, sizeof(s_mac) - 1);
  s_mac[sizeof(s_mac) - 1] = 0;
  Serial.printf("[scale] learned scale %s\n", s_mac);
}

// One decoded packet from our scale (called with s_lock held).
void onPacket(float kg, bool stable, const char *mac) {
  uint32_t now = millis();
  s_lastPktMs = now;
  if (!s_inSession) {
    s_inSession = true;
    s_emitted = false;
    s_lastLiveKg = -1;
    status("Reading");
    // The scale keeps showing (and broadcasting) its locked value for a while
    // after a stand: that echo opens a "new" session with a stable packet of the
    // same weight. It's the same stand, not a new weigh-in.
    if (stable && s_lastFinalMs && now - s_lastFinalMs < ECHO_MS &&
        fabsf(kg - s_lastFinalKg) < 0.15f) {
      s_emitted = true;
      s_emittedKg = kg;
    }
  }

  // Stepped off and back on while the scale stayed awake -> a new stand.
  if (s_emitted && kg < s_emittedKg * STEP_OFF_FRACTION) s_emitted = false;

  if (stable) {
    if (!s_emitted && kg >= MIN_KG) {
      s_emitted = true;
      s_emittedKg = kg;
      s_lastFinalKg = kg;
      s_lastFinalMs = now;
      learn(mac);
      Serial.printf("[okok] FINAL %.2f kg\n", kg);
      if (s_weightCb) s_weightCb(kg, true, 0);
    }
    return;
  }

  // Live frame. After the lock the scale keeps broadcasting the same stand;
  // ignore those until a new stand starts.
  if (s_emitted || kg < MIN_KG) return;
  if (now - s_lastLiveMs < LIVE_MIN_GAP_MS) return;
  if (fabsf(kg - s_lastLiveKg) < 0.05f && now - s_lastLiveMs < 1000) return;
  s_lastLiveMs = now;
  s_lastLiveKg = kg;
  if (s_weightCb) s_weightCb(kg, false, 0);
}

// ── CF632 (connection-based) ─────────────────────────────────────────────────
// One connection lasts while the scale is awake. A stand is reported once:
// with impedance when the scale measures it (barefoot), else without it once
// the weight has been stable a while or the scale finishes. A connection only
// reports a stand it saw being measured, so reconnecting to a scale still
// showing a finished weigh-in doesn't report it again.
struct CfStand {
  bool sawLive;                    // a measuring / stable frame on this connection
  bool emitted;                    // this stand reported
  float emittedKg;
  float stableKg;                  // weight while stable, waiting for impedance
  uint32_t stableSince;            // millis() it became stable (0 = not stable)
  uint32_t lastFrameMs;
};
CfStand s_cf;
const uint32_t CF_NO_IMPEDANCE_MS = 7000;   // stable this long without impedance -> report weight only

void cfFinal(float kg, float ohm) {    // s_lock held
  s_cf.emitted = true;
  s_cf.emittedKg = kg;
  s_cf.stableSince = 0;
  s_lastFinalKg = kg;
  s_lastFinalMs = millis();
  learn(s_cfMac);
  Serial.printf("[cf632] FINAL %.2f kg, %.1f ohm\n", kg, ohm);
  if (s_weightCb) s_weightCb(kg, true, ohm);
}

void cfFrame(const uint8_t *d, size_t len) {
  if (len != 15 || d[0] != 0x01 || d[1] != 0x0D) return;
  uint8_t st = d[2];
  float kg = (d[4] | (d[5] << 8)) / 100.0f;
  float z50 = (d[10] | (d[11] << 8)) / 10.0f;
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return;
  uint32_t now = millis();
  s_cf.lastFrameMs = now;
  s_lastPktMs = now;
  bool idle = st == 0x0D || kg < MIN_KG;
  // Stepped off (or back on with the weight changed a lot): a new stand.
  if (s_cf.emitted && (kg < MIN_KG || kg < s_cf.emittedKg * STEP_OFF_FRACTION)) {
    s_cf.emitted = false;
    s_cf.stableSince = 0;
  }
  if (!idle && !s_cf.emitted) {
    bool done = st & 0x20;           // impedance measured (0x25 / 0x65 / 0xA5)
    bool stable = st & 0x04;         // weight stable (0x05 / 0x15 and the above)
    if (!done) s_cf.sawLive = true;
    if (s_cf.sawLive && done && z50 > 0) {
      cfFinal(kg, z50);
    } else if (s_cf.sawLive && stable) {
      if (!s_cf.stableSince || fabsf(kg - s_cf.stableKg) > 0.1f) {
        s_cf.stableSince = now;
        s_cf.stableKg = kg;
      }
      if ((done && z50 <= 0) || now - s_cf.stableSince > CF_NO_IMPEDANCE_MS)
        cfFinal(kg, 0);              // no impedance (e.g. socks): the weight alone
    } else {
      s_cf.stableSince = 0;
    }
    if (!s_cf.emitted && st == 0x01 && now - s_lastLiveMs >= LIVE_MIN_GAP_MS &&
        fabsf(kg - s_lastLiveKg) >= 0.05f) {
      s_lastLiveMs = now;
      s_lastLiveKg = kg;
      if (s_weightCb) s_weightCb(kg, false, 0);
    }
  }
  xSemaphoreGive(s_lock);
}

void cfNotify(NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) { cfFrame(data, len); }

const NimBLEUUID CF_SVC((uint16_t)0xFFF0), CF_WRITE((uint16_t)0xFFF1), CF_NOTIFY((uint16_t)0xFFF3);

// Connect, listen until the scale goes to sleep (it drops the connection).
void cfSession(NimBLEScan *scan) {
  scan->stop();
  NimBLEClient *c = NimBLEDevice::getClientListSize() ? NimBLEDevice::getClientList()->front()
                                                     : NimBLEDevice::createClient();
  c->setConnectTimeout(6);
  Serial.printf("[cf632] connecting to %s\n", s_cfMac);
  bool ok = c->connect(s_cfAddr, true);
  NimBLERemoteService *svc = ok ? c->getService(CF_SVC) : nullptr;
  NimBLERemoteCharacteristic *nt = svc ? svc->getCharacteristic(CF_NOTIFY) : nullptr;
  NimBLERemoteCharacteristic *wr = svc ? svc->getCharacteristic(CF_WRITE) : nullptr;
  if (!nt || !nt->subscribe(true, cfNotify, true)) {
    Serial.printf("[cf632] %s\n", ok ? "no measurement service" : "connect failed");
    if (c->isConnected()) c->disconnect();
    s_cfRetryAfter = millis() + 3000;
    return;
  }
  if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
    s_cf = {};
    s_cf.lastFrameMs = millis();
    xSemaphoreGive(s_lock);
  }
  if (wr) {
    uint8_t p[8];
    memcpy(p, s_profile, sizeof(p));
    p[7] = 0;
    for (int i = 1; i < 7; i++) p[7] ^= p[i];
    wr->writeValue(p, sizeof(p), true);
  }
  Serial.println("[cf632] connected");
  status("Reading");
  while (c->isConnected() && !s_pairing) {
    s_heartbeat = millis();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
      // Stable but the impedance frame never came: report the weight anyway.
      if (s_cf.sawLive && !s_cf.emitted && s_cf.stableSince &&
          millis() - s_cf.stableSince > CF_NO_IMPEDANCE_MS)
        cfFinal(s_cf.stableKg, 0);
      bool quiet = millis() - s_cf.lastFrameMs > 60000;   // awake but silent: let go
      xSemaphoreGive(s_lock);
      if (quiet) break;
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
  if (c->isConnected()) c->disconnect();
  Serial.println("[cf632] disconnected");
  s_cfRetryAfter = millis() + 3000;
  status("Ready");
}

class AdvCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice *dev) override {
    if (!dev->haveManufacturerData()) return;
    std::string m = dev->getManufacturerData();     // includes company-id bytes
    const uint8_t *b = (const uint8_t *)m.data();

    // CF632: 1 byte, then the scale's own MAC (as its address), then zeros.
    if (m.size() >= 7 && m.size() != 15) {
      const uint8_t *a = dev->getAddress().getNative();   // little-endian
      bool isCf = true;
      for (int i = 0; i < 6 && isCf; i++) isCf = b[1 + i] == a[5 - i];
      if (!isCf) return;
      std::string addr = dev->getAddress().toString();   // "aa:bb:cc:dd:ee:ff", lowercase
      if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return;
      noteNearby(addr.c_str(), dev->getRSSI(), 0, true);
      bool ours = !s_mac[0] || strcmp(addr.c_str(), s_mac) == 0;
      bool awake = false;
      if (ours) {
        uint32_t now = millis();
        uint32_t oldest = s_cfAdvMs[s_cfAdvI];          // the advert CF_AWAKE_N - 1 before this one
        s_cfAdvMs[s_cfAdvI] = now;
        s_cfAdvI = (s_cfAdvI + 1) % CF_AWAKE_N;
        awake = oldest && now - oldest <= CF_AWAKE_MS;
      }
      if (ours && awake && !s_pairing && !s_cfWanted && millis() >= s_cfRetryAfter) {
        s_cfAddr = dev->getAddress();
        strncpy(s_cfMac, addr.c_str(), sizeof(s_cfMac) - 1);
        s_cfMac[sizeof(s_cfMac) - 1] = 0;
        s_cfWanted = true;
      }
      xSemaphoreGive(s_lock);
      return;
    }

    if (m.size() != 15) return;
    if (b[0] != 0xC0 || b[6] != 0x0A || b[7] != 0x11) return;

    char mac[18];
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             b[9], b[10], b[11], b[12], b[13], b[14]);
    float kg = ((b[2] << 8) | b[3]) / 100.0f;
    bool stable = (b[8] == 0x25);

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return;
    noteNearby(mac, dev->getRSSI(), kg, false);
    // Weights only from our scale (or any, until one is learned), never while pairing.
    if (!s_pairing && (!s_mac[0] || strcmp(mac, s_mac) == 0)) onPacket(kg, stable, mac);
    xSemaphoreGive(s_lock);
  }
};

void startScan(NimBLEScan *scan) {
  scan->setActiveScan(false);       // passive: the weight is in the advert itself
  scan->setInterval(100);
  scan->setWindow(80);              // leave radio time for WiFi coexistence
  scan->setDuplicateFilter(false);  // payload changes every packet — see them all
  scan->setMaxResults(0);           // callbacks only, don't accumulate results
  scan->start(0, nullptr, false);   // 0 = scan forever
}

void scanTask(void *) {
  NimBLEDevice::init("");
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(new AdvCallbacks(), true);  // want duplicates
  startScan(scan);
  Serial.println("[scale] passive scan running");
  status("Ready");

  for (;;) {
    s_heartbeat = millis();
    if (s_cfWanted) {
      if (!s_pairing) cfSession(scan);
      s_cfWanted = false;
      startScan(scan);
    }
    if (!scan->isScanning()) {
      Serial.println("[scale] scan stopped -> restarting");
      startScan(scan);
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
      if (s_inSession && millis() - s_lastPktMs > SESSION_IDLE_MS) {
        s_inSession = false;
        s_emitted = false;
        s_lastLiveKg = -1;
        status("Ready");
      }
      xSemaphoreGive(s_lock);
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

}  // namespace

namespace OkokScale {

void setWeightCallback(WeightCallback cb) { s_weightCb = cb; }
void setStatusCallback(StatusCallback cb) { s_statusCb = cb; }
uint32_t heartbeat() { return s_heartbeat; }

void setLearnedMac(const char *mac) {
  strncpy(s_mac, mac ? mac : "", sizeof(s_mac) - 1);
  s_mac[sizeof(s_mac) - 1] = 0;
}
const char *learnedMac() { return s_mac; }

void setProfile(bool male, int heightCm, int age) {
  s_profile[2] = male ? 1 : 0;
  s_profile[4] = (uint8_t)constrain(heightCm, 100, 230);
  s_profile[5] = (uint8_t)constrain(age, 10, 99);
}

int nearby(Nearby *out, int max, uint32_t maxAgeMs) {
  Nearby fresh[NEARBY_MAX];
  int n = 0;
  if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) return 0;
  uint32_t now = millis();
  for (int i = 0; i < s_nNearby; i++)
    if (now - s_nearby[i].seenMs <= maxAgeMs) fresh[n++] = s_nearby[i];
  xSemaphoreGive(s_lock);
  for (int i = 1; i < n; i++)                       // strongest signal first
    for (int j = i; j > 0 && fresh[j - 1].rssi < fresh[j].rssi; j--) {
      Nearby t = fresh[j]; fresh[j] = fresh[j - 1]; fresh[j - 1] = t;
    }
  if (n > max) n = max;
  for (int i = 0; i < n; i++) out[i] = fresh[i];
  return n;
}

void setPairing(bool on) {
  s_pairing = on;
  if (!on || !s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
  s_nNearby = 0;                    // a fresh list for each pairing session
  s_inSession = false;              // and drop any half-finished weigh-in
  s_emitted = false;
  xSemaphoreGive(s_lock);
}

void startTask() {
  if (!s_lock) s_lock = xSemaphoreCreateMutex();
  // Room for a GATT client connection (CF632) as well as the scan.
  xTaskCreatePinnedToCore(scanTask, "scale", 8192, nullptr, 2, nullptr, 0);
}

}  // namespace OkokScale
