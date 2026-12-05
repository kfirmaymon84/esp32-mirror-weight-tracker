"""
Body-composition test tool for the Lefu CF632BLE scale (Unique Health app).

Connects to the scale, shows each weigh-in's weight and impedance, estimates
body fat and water from published formulas, then asks what the Unique Health
app showed for the same weigh-in and appends everything to a CSV file. After a
few weigh-ins the CSV shows which formula (if any) tracks the app.

Protocol (found by capture, firmware 005.002): service FFF0, notifications on
FFF3. Measurement frame, 15 bytes:
    01 0D state 00 Wlo Whi 00 00 00 f1 Z1lo Z1hi f2 Z2lo Z2hi
    weight = W / 100 kg; Z1 / Z2 = impedance / 10 ohm at f1 / f2 kHz (50, 100)
    state:  0x01 measuring, 0x05/0x15 weight stable, 0x25 impedance done,
            0x65 locked, 0xA5 finished, 0x0D idle
A profile command FE 01 sex activity height age unit xor is written to FFF1 as
the Excelvan CF36x driver in openScale does; whether this scale needs it is
not known yet.

Run:  python cf632_bodycomp.py --height 180 --age 40 --sex m
      (step on barefoot; Ctrl+C to quit). After each reading the tool lets go of
      the scale so the phone app can connect: weigh in again with the app, type
      its numbers in, close the app, press Enter, and the next round starts.
"""

import argparse
import asyncio
import csv
import os
import sys
import time
from datetime import datetime

from bleak import BleakClient, BleakScanner

NAME = "CF632BLE"


def u16(n):
    return f"0000{n:04x}-0000-1000-8000-00805f9b34fb"


def parse(d: bytes):
    """Measurement frame -> dict, or None for anything else."""
    if len(d) != 15 or d[0] != 0x01 or d[1] != 0x0D:
        return None
    return {"state": d[2], "kg": int.from_bytes(d[4:6], "little") / 100,
            "f1": d[9], "z1": int.from_bytes(d[10:12], "little") / 10,
            "f2": d[12], "z2": int.from_bytes(d[13:15], "little") / 10}


def estimates(kg, z, height, age, male):
    """Published BIA equations. They were made for hand-to-foot impedance, so
    on this feet-only scale treat them as candidates to compare, not truth."""
    h2z = height * height / z
    bmi = kg / (height / 100) ** 2
    # Sun et al. 2003 (Am J Clin Nutr 77:331), fat-free mass and total body water
    ffm = (-10.68 + 0.65 * h2z + 0.26 * kg + 0.02 * z) if male else \
          (-9.53 + 0.69 * h2z + 0.17 * kg + 0.02 * z)
    tbw = (1.20 + 0.45 * h2z + 0.18 * kg) if male else (3.75 + 0.45 * h2z + 0.11 * kg)
    # Deurenberg 1991 (from BMI, age and sex only; no impedance), for reference
    fat_bmi = 1.2 * bmi + 0.23 * age - 10.8 * (1 if male else 0) - 5.4
    return {"bmi": round(bmi, 1), "fat_sun": round(100 * (kg - ffm) / kg, 1),
            "water_sun": round(100 * tbw / kg, 1), "fat_bmi": round(fat_bmi, 1)}


FIELDS = ["time", "kg", "f1_khz", "z1_ohm", "f2_khz", "z2_ohm", "bmi", "fat_sun", "water_sun",
          "fat_bmi", "app_fat", "app_water", "app_muscle", "app_other"]


async def ask(prompt):
    return (await asyncio.get_running_loop().run_in_executor(None, input, prompt)).strip()


async def session(args, results):
    """One connection, until a reading completes (then let go, so the phone
    app can connect for the comparison) or the scale disconnects."""
    dev = await BleakScanner.find_device_by_filter(
        lambda d, a: (a.local_name or d.name or "") == NAME, timeout=60)
    if not dev:
        print("scale not found - tap it to wake it")
        return
    male = args.sex == "m"
    cfg = bytearray([0xFE, 0x01, 1 if male else 0, args.activity, args.height, args.age, 0x01, 0])
    for b in cfg[1:7]:
        cfg[7] ^= b
    last = {"state": None, "kg": None}
    done = asyncio.Event()
    labels = {0x01: "measuring", 0x05: "stable", 0x15: "stable", 0x25: "impedance done",
              0x65: "locked", 0x0D: "idle"}

    def on_notify(_, data):
        f = parse(bytes(data))
        if not f:
            return
        if (f["state"], f["kg"]) != (last["state"], last["kg"]):
            what = labels.get(f["state"], f"state 0x{f['state']:02x}")
            imp = f"  |  {f['z1']:.1f} / {f['z2']:.1f} ohm" if f["z1"] else ""
            print(f"\r  live: {f['kg']:6.2f} kg  {what:15}{imp}        ", end="", flush=True)
            last["kg"] = f["kg"]
        if f["state"] & 0x20 and f["z1"] > 0 and last["state"] is not None and not last["state"] & 0x20:
            results.put_nowait(f)
            done.set()
        last["state"] = f["state"]

    async with BleakClient(dev, timeout=20) as client:
        await client.start_notify(u16(0xFFF3), on_notify)
        await client.write_gatt_char(u16(0xFFF1), cfg, response=True)
        print("connected - step on the scale barefoot")
        while client.is_connected and not done.is_set():
            await asyncio.sleep(0.5)
    print("\nreading done - disconnected from the scale" if done.is_set() else "\nscale disconnected")


async def main():
    p = argparse.ArgumentParser()
    p.add_argument("--height", type=int, required=True, help="cm")
    p.add_argument("--age", type=int, required=True)
    p.add_argument("--sex", choices=["m", "f"], required=True)
    p.add_argument("--activity", type=int, default=1, help="0 normal, 1 moderate, 2 athlete")
    p.add_argument("--csv", default=os.path.join(os.path.dirname(__file__), "..", "captures",
                                                 "cf632_readings.csv"))
    args = p.parse_args()
    os.makedirs(os.path.dirname(os.path.abspath(args.csv)), exist_ok=True)
    new = not os.path.exists(args.csv)
    results = asyncio.Queue()
    resume = asyncio.Event()
    resume.set()

    async def connector():
        while True:
            await resume.wait()
            try:
                await session(args, results)
            except Exception as e:
                print(f"\nconnection error: {e}")
            await asyncio.sleep(3)

    task = asyncio.create_task(connector())
    with open(args.csv, "a", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=FIELDS)
        if new:
            w.writeheader()
        while True:
            f = await results.get()
            resume.clear()                 # stay off the scale until the app values are in
            e = estimates(f["kg"], f["z1"], args.height, args.age, args.sex == "m")
            print(f"\n\n=== {f['kg']:.2f} kg | impedance {f['z1']:.1f} ohm @ {f['f1']} kHz, "
                  f"{f['z2']:.1f} ohm @ {f['f2']} kHz")
            print(f"    BMI {e['bmi']} | body fat: Sun2003 {e['fat_sun']}%  BMI-based {e['fat_bmi']}%"
                  f" | water: Sun2003 {e['water_sun']}%")
            print("    Now turn on the phone's Bluetooth, step on again with the Unique Health app")
            print("    open, then type its results here (Enter to skip a value).")
            row = {"time": datetime.now().isoformat(timespec="seconds"), "kg": f["kg"],
                   "f1_khz": f["f1"], "z1_ohm": f["z1"], "f2_khz": f["f2"], "z2_ohm": f["z2"], **e}
            row["app_fat"] = await ask("    app body fat %: ")
            row["app_water"] = await ask("    app body water %: ")
            row["app_muscle"] = await ask("    app muscle (as shown, kg or %): ")
            row["app_other"] = await ask("    anything else from the app (free text): ")
            w.writerow(row)
            fh.flush()
            print(f"    saved to {os.path.abspath(args.csv)}")
            await ask("    Close the app (or phone Bluetooth off), then press Enter to reconnect: ")
            resume.set()
    task.cancel()


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        # A made-up frame in the captured layout: 80.00 kg, 500.0 / 470.0 ohm.
        f = parse(bytes.fromhex("010d2500401f00000032 8813 645c12".replace(" ", "")))
        assert f == {"state": 0x25, "kg": 80.0, "f1": 50, "z1": 500.0, "f2": 100, "z2": 470.0}, f
        print("parse ok:", f)
        print("estimates:", estimates(80.0, 500.0, 175, 35, True))
        sys.exit(0)
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
