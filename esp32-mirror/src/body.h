#pragma once
#include <stdint.h>

// Body composition from a body-composition scale's foot-to-foot impedance
// (50 kHz), with the published Tanita equations (manufacturer's, as given in
// Jebb et al. 2000, Br J Nutr 83:115):
//   men:   body density = 1.100696 - 0.107903 * W * Z / H^2 + 0.00017 * Z
//          fat % = (4.57 / density - 4.142) * 100              (Siri)
//   women: fat-free mass = 13.96674 + 0.348613 * H^2 / Z + 0.168998 * W
// W = weight (kg), H = height (cm), Z = impedance (ohm). Water is taken as
// 73.2 % of the fat-free mass (the usual hydration constant). These are
// estimates: good for following a trend, not exact for one reading.

struct BodyComp {
  bool ok = false;
  float fatPct = 0;     // body fat, % of weight
  float fatKg = 0;
  float leanKg = 0;     // fat-free mass
  float waterPct = 0;   // body water, % of weight
  float waterKg = 0;
};

// sex: 'm' / 'f'; anything else (or a missing height / impedance) → ok = false.
BodyComp bodyComp(float kg, float ohm, float heightCm, char sex);

// The body-fat history: every stored reading that has an impedance, with its
// body fat and a smoothed trend (like the weight trend: each day pulls the
// trend BODY_TREND_ALPHA of the way toward that day's value). Recomputed by
// bodyRefresh() — call it after the history, height or sex change.
void bodyRefresh(float heightCm, char sex);
int bodyCount();                    // readings with body fat
int bodyIndex(int i);               // its index in the history (0 = oldest)
float bodyFatAt(int i);             // its body fat %
float bodyTrendAt(int i);           // the trend there
float bodyTrendLast();              // NAN if none
// Trend as it stood `days` days before `now` (NAN if no reading that old).
float bodyTrendDaysAgo(int days, uint32_t now);
// Latest reading's full breakdown (ok = false if the latest has no impedance).
BodyComp bodyLatest(float heightCm, char sex);
