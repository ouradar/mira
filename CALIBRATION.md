# Calibration Playbook

How to bring trxd back to known timing after the hardware or the master clock changes: reset, run briefly, measure, write the measured values, verify.

trxd derives most of its timing from the FPGA's filters (`config::duc_delay()`, `config::ddc_delay()`), which follow any decimation and clock rate by themselves. Two constants are measured instead, because they cover the paths outside the FPGA radio (JESD204B, the AD9371, the analog chain, the trigger pin):

| Constant | What it sets | Measured with |
|---|---|---|
| `rx_offset` | range gate 0 is where the TX leakage reaches 50% | the RX capture, by `util/calibrate.py` |
| `trig_offset` | the trigger windows open at the RF's 50% point | the scope, by hand |

## When to calibrate

| Change | `rx_offset` | `trig_offset` |
|---|---|---|
| `master_clock_rate` (each rate has its own AD9371 profile) | measure | measure |
| FPGA image, UHD/MPM upgrade, another N310 | measure | measure |
| RF cabling, coupler, amplifier (the leakage path) | measure | check |
| Scope probe or trigger cabling | — | measure |
| Decimation, `freq`, gains, PRF, pulse width | — (derived) | — (derived) |

Values so far:

| `master_clock_rate` | `rx_offset` | `trig_offset` | Preference file |
|---|---|---|---|
| 122.88 MHz | 1.754 µs (2026-12-19) | not measured (0.56 µs kept) | `pref-122.88.conf` |
| 125 MHz | 1.629 µs (2026-12-17) | 0.56 µs (2026-12-17, dummy-burst trigger) | `pref.conf` |
| 153.6 MHz | 1.411 µs (2026-12-19) | not measured (0.56 µs kept) | `pref-153.6.conf` |

## 1. Reset

Start from a known state, so that what you measure is the new setup and nothing left over from the last one.

- [ ] **FPGA image:** the N310 runs the HG trigger-shaper image (see CLAUDE.md, UHD version). trxd's log shows `Trigger shaper ... status 0xa75a02..`; without it, there is no trigger.
- [ ] **Versions:** host UHD and MPM match (`uhd_find_devices` shows `rpc_version: 2` for 4.11). After a host UHD change, rebuild with `make -B`.
- [ ] **GPIO sources:** after another program used the front panel, run `systemctl restart usrp-hwd` on the N310 (MPM only ORs pin sources in, see CLAUDE.md). Loading an FPGA image resets them too.
- [ ] **Network (macOS):** the static ARP entry for the SFP port is set (`arp -an -i en0` shows `permanent`; see README, Host Network Setup).
- [ ] **Preference file:** for a new clock rate, copy `pref.conf` to `pref-<rate>.conf` and change `master_clock_rate`. Keep the RF setup the same as in normal use: `rx_offset` includes the leakage path.
- [ ] **Build:** `make`.

`python3 util/calibrate.py preflight --pref <file>` checks the network and the build.

## 2. Smoke run

```
./trxd --pref <file> --duration 30
```

The run is good when the log shows:

- `Master clock rate:` the rate asked for
- `Center frequency ... -> ...` and `TX ch N actual ... exact` on both channels (below 300 MHz, no `WARNING: ... RX ... != TX`)
- the trigger windows and `Trigger shaper ... status 0xa75a02..`
- at exit: RX `dropped`, `timeout`, `overflow` and `gaps` all 0; TX `underflow`, `seq_error` and `late` all 0; ACKs within a lead (50 ms of pulses) of the pulses sent
- `Sensors probed ... 0 warnings`

If trxd fails at once with `No route to host` while `ping` works, macOS's Local Network Privacy is blocking the session that started it: start it through `ssh localhost` (`--ssh` in `calibrate.py`).

## 3. Measure and write `rx_offset`

```
python3 util/calibrate.py measure --pref <file> --write [--ssh]
```

This runs trxd for 10 s with `rx_offset = 0` and a rect pulse, from a copy of the preference file in `data/cal/`. Range zero is then the DUC + DDC delays alone. The script averages the 16 captured pulses, removes the DC offset and finds the leakage's 50% point; `rx_offset` is the time from the DUC + DDC delays to that point. Gate 0 is the delay rounded to whole RX samples, so the script adds the rounding back (trxd logs both: `RX range zero is 26 samples ... (exact 26.0000)`). `--write` changes only the `rx_offset` line of the file.

Use the finest decimation pair you can (the default TX 2 / RX 8): the rise then spans a few gates and the 50% point is good to a few ns. At RX 64 and above the leakage rises within one gate.

The two channels should agree within ~1 ns. If they do not, or the run had problems (the script lists them with `!`), fix that and measure again.

## 4. Verify

```
python3 util/calibrate.py verify --pref <file> [--decim 2/8 8/8 2/32] [--ssh]
```

This runs trxd with the file's `rx_offset` at each TX/RX decimation pair and checks that the leakage's 50% point lands where `rx_delay()` predicts, within 0.25 RX samples (`--tol`). The pair that was measured checks the write; the others check that the derived DUC/DDC delays still hold at this clock rate. A pair that fails while the measured one passes points at the derived delays (an FPGA change), not at `rx_offset`.

`python3 util/calibrate.py all --pref <file>` runs preflight, measure --write and verify in one go. Every run's preferences, log and capture are kept in `data/cal/` under one time stamp.

## 5. Trigger (`trig_offset`, on the scope)

1. Scope ch 1 on a pin of window A (FP0 pin 0, with the default `trig_window_pins`), ch 2 on the RF (through an attenuator or the coupler), triggered on ch 1.
2. Run with window A at `trig_window_delay = 0` and a rect pulse. The pin should then rise at the RF's 50% point.
3. Measure Δ = (RF 50% point) − (where the pin's edge starts), the same convention as the 2026-12-17 measurement. Save a screenshot with `python3 util/rigol-shot.py`.
4. Set `trig_offset` to the old value + Δ, run again and check that Δ is within a few ns. Repeat at a second TX decimation (the window follows `duc_delay(tx)`).

## 6. Record

- In the preference file: the measured value, the date, the decimations measured and verified, in the comment above the value (as in `pref-153.6.conf`).
- Add the values to the table at the top of this file.
- `data/` is not in git: copy into the comments whatever should outlast the logs.
- If the default setup changes (a new `master_clock_rate` in `pref.conf`), also change the defaults and their comments in `include/config.hpp`.
