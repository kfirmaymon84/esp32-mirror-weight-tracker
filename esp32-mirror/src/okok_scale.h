#pragma once
#include <functional>
#include <stdint.h>

// Reads weight from the supported BLE bathroom scales — no pairing, no app, no keys:
//
// OKOK / Chipsea "body fat scale" (e.g. model P-01): passively, from its
// advertisements. Manufacturer data (15 bytes incl. the 2 company-id bytes):
//   C0 ctr W_hi W_lo M_hi M_lo 0A 11 flag MAC[6]
//   weight = [2:4] big-endian / 100 kg; flag 0x24 = measuring, 0x25 = locked.
//
// Lefu CF632BLE ("Unique Health" app): a body-composition scale. It advertises
// only who it is (manufacturer data = 1 byte + its own MAC + zeros); the
// weigh-in comes over a connection: service FFF0, notifications on FFF3, a
// 15-byte frame  01 0D state 00 Wlo Whi 00 00 00 32 Z50lo Z50hi 64 Z100lo Z100hi
//   weight = little-endian / 100 kg; Z = impedance / 10 ohm at 50 and 100 kHz.
//   state: 0x01 measuring, 0x05/0x15 weight stable, 0x25 impedance done,
//          0x65 locked, 0xA5 finished, 0x0D idle.
// The scale sends impedance only (no body fat); body.* turns it into body fat.
//
// Callback: kg = weight, stable = true once per weigh-in for the locked final
// reading (false for live updates while the weight settles); ohm = impedance
// at 50 kHz with the final reading (0 = none: the OKOK scale, or not barefoot).
namespace OkokScale {

using WeightCallback = std::function<void(float kg, bool stable, float ohm)>;
using StatusCallback = std::function<void(const char *status)>;  // "Ready" / "Reading"

void setWeightCallback(WeightCallback cb);
void setStatusCallback(StatusCallback cb);
void startTask();                  // NimBLE init + continuous passive scan (core 0)
uint32_t heartbeat();              // millis() of the scan task's last tick (watchdog)

// Scale identity: lock onto one scale so a neighbour's scale is ignored.
// "" = accept any supported scale; the first locked reading then learns its MAC.
void setLearnedMac(const char *mac);
const char *learnedMac();          // "aa:bb:cc:dd:ee:ff" or "" if none yet

// The user's profile, sent to a CF632 when it connects (as its app does).
void setProfile(bool male, int heightCm, int age);

// Pairing: every scale heard recently (any MAC), strongest signal first.
// A scale only broadcasts while someone stands on it (the CF632: while it is
// awake), so the user steps on theirs to make it appear. While pairing is on,
// no weights are reported.
struct Nearby {
  char mac[18];
  int rssi;                        // dBm
  float kg;                        // last weight it broadcast (0: a CF632, weight not broadcast)
  bool body;                       // a body-composition scale (CF632)
  uint32_t seenMs;                 // millis() when last heard
};
int nearby(Nearby *out, int max, uint32_t maxAgeMs);
void setPairing(bool on);

}  // namespace OkokScale
