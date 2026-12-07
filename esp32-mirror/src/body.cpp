#include "body.h"

#include <math.h>

#include "config.h"
#include "history.h"

BodyComp bodyComp(float kg, float ohm, float heightCm, char sex) {
  BodyComp b;
  if (kg < 20 || ohm < 150 || ohm > 1500 || heightCm < 100 || (sex != 'm' && sex != 'f'))
    return b;
  float h2 = heightCm * heightCm;
  float fat;
  if (sex == 'm') {
    float bd = 1.100696f - 0.107903f * kg * ohm / h2 + 0.00017f * ohm;
    if (bd <= 0.9f) return b;
    fat = (4.57f / bd - 4.142f) * 100;
  } else {
    float ffm = 13.96674f + 0.348613f * h2 / ohm + 0.168998f * kg;
    fat = (kg - ffm) / kg * 100;
  }
  if (fat < 3 || fat > 70) return b;
  b.ok = true;
  b.fatPct = fat;
  b.fatKg = kg * fat / 100;
  b.leanKg = kg - b.fatKg;
  b.waterKg = 0.732f * b.leanKg;
  b.waterPct = b.waterKg / kg * 100;
  return b;
}

static int s_n = 0;
static int16_t s_idx[HISTORY_MAX];
static float s_fat[HISTORY_MAX], s_trend[HISTORY_MAX];

void bodyRefresh(float heightCm, char sex) {
  s_n = 0;
  float t = 0, base = 0, pull = 1, sum = 0;
  int nDay = 0;
  long prevDay = -1;
  int n = historyCount();
  for (int i = 0; i < n; i++) {
    Reading r = historyAt(i);
    if (r.ohm <= 0) continue;
    BodyComp b = bodyComp(r.kg, r.ohm, heightCm, sex);
    if (!b.ok) continue;
    long day = historyDay(r.ts);
    int k = s_n;
    if (k > 0 && day >= 0 && day == prevDay) {     // same day: one day's mean
      sum += b.fatPct;
      nDay++;
    } else {
      float days = (k > 0 && day >= 0 && prevDay >= 0) ? (float)(day - prevDay) : 1;
      base = k == 0 ? b.fatPct : t;
      pull = k == 0 ? 1 : 1.0f - powf(1.0f - BODY_TREND_ALPHA, days);
      sum = b.fatPct;
      nDay = 1;
    }
    t = base + pull * (sum / nDay - base);
    s_idx[k] = (int16_t)i;
    s_fat[k] = b.fatPct;
    s_trend[k] = t;
    s_n++;
    prevDay = day;
  }
}

int bodyCount() { return s_n; }
int bodyIndex(int i) { return (i >= 0 && i < s_n) ? s_idx[i] : -1; }
float bodyFatAt(int i) { return (i >= 0 && i < s_n) ? s_fat[i] : NAN; }
float bodyTrendAt(int i) { return (i >= 0 && i < s_n) ? s_trend[i] : NAN; }
float bodyTrendLast() { return s_n ? s_trend[s_n - 1] : NAN; }

float bodyTrendDaysAgo(int days, uint32_t now) {
  if (now < 1700000000UL) return NAN;
  uint32_t cut = now - (uint32_t)days * 86400UL;
  for (int i = s_n - 1; i >= 0; i--) {
    uint32_t ts = historyAt(s_idx[i]).ts;
    if (ts > 1700000000UL && ts <= cut) return s_trend[i];
  }
  return NAN;
}

BodyComp bodyLatest(float heightCm, char sex) {
  if (historyCount() == 0) return BodyComp();
  Reading r = historyLast();
  return bodyComp(r.kg, r.ohm, heightCm, sex);
}
