#!/usr/bin/env python3
"""Calibrate rx_offset after a hardware or master clock change (see CALIBRATION.md).

    python3 util/calibrate.py preflight [--pref FILE]
    python3 util/calibrate.py measure   [--pref FILE] [--write] [--ssh]
    python3 util/calibrate.py verify    [--pref FILE] [--decim 2/8 8/8 2/32] [--ssh]
    python3 util/calibrate.py all       [--pref FILE] [--ssh]    # preflight, measure --write, verify

Run from the repo root. Every run of trxd uses a copy of the preference file in data/cal/,
with waveform = rect (a sharp leakage edge) and, for measure, rx_offset = 0; the log, the
preferences and the capture of each run are kept there under the same time stamp.

measure: with rx_offset = 0, rx_delay() is the DUC + DDC delays alone (config::duc_delay(),
config::ddc_delay()), so the time from there to the 50% point of the TX leakage's rise is
rx_offset itself. Gate 0 is rx_delay() rounded to whole RX samples; trxd logs both, and the
rounding is added back. --write puts it in the preference file (the rx_offset line only).

verify: runs with the file's rx_offset at each TX/RX decimation pair and checks that the
leakage's 50% point lands where rx_delay() predicts (gate exact - whole, within half a sample
of gate 0), within --tol RX samples. A pair other than the one measured also checks the
derived DUC/DDC delays at this master clock rate.

--ssh starts trxd through "ssh localhost", for a session that macOS's Local Network Privacy
blocks (trxd then fails with "No route to host" while ping works).
"""

import argparse
import datetime
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dataview import load  # noqa: E402

CAPTURE = "data/rx_samples.mira"
CAL_DIR = "data/cal"


# region Preference file


def pref_get(text, key):
    """The value of key in a preference file's text, or None."""
    m = re.search(rf"^\s*{key}\s*=\s*([^#\n]*?)\s*(#.*)?$", text, re.M)
    return m.group(1) if m else None


def pref_set(text, key, value):
    """Text with key set to value; keeps the line's alignment and comment, or appends it."""
    pattern = re.compile(rf"^(\s*{key}\s*=\s*)([^#\n]*?)(\s*)(#.*)?$", re.M)
    m = pattern.search(text)
    if not m:
        return text.rstrip("\n") + f"\n{key} = {value}\n"
    old_len = len(m.group(2)) + len(m.group(3))
    pad = " " * max(1, old_len - len(value)) if m.group(4) else ""
    line = m.group(1) + value + pad + (m.group(4) or "")
    return text[: m.start()] + line + text[m.end() :]


# endregion

# region Running trxd


def run_trxd(pref_text, name, duration, ssh, stamp):
    """Runs trxd with pref_text; returns (log text, path of the kept capture or None)."""
    os.makedirs(CAL_DIR, exist_ok=True)
    base = os.path.join(CAL_DIR, f"{stamp}-{name}")
    with open(base + ".conf", "w") as f:
        f.write(pref_text)
    if os.path.exists(CAPTURE):
        os.remove(CAPTURE)  # so a stale capture is never measured

    args = ["./trxd", "--pref", base + ".conf", "--duration", f"{duration:g}"]
    if ssh:
        remote = f"cd {shlex.quote(os.getcwd())} && exec " + " ".join(shlex.quote(a) for a in args)
        args = ["ssh", "-tt", "-o", "BatchMode=yes", "localhost", remote]
    print(f"  running trxd for {duration:g} s ({name}), log {base}.log", flush=True)
    for attempt in range(2):
        # MPM needs a few seconds after a session ends before it opens the next one;
        # back to back, the open can fail with "GetDeviceInfo RPC failed: Deadline Exceeded"
        time.sleep(5)
        proc = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        log = proc.stdout.decode(errors="replace").replace("\r", "")
        if "RPC failed" not in log or attempt:
            break
        print("  MPM did not answer (RPC failed), trying once more", flush=True)
    log = re.sub(r"\x1b\[[0-9;]*m", "", log)  # UHD's colors
    with open(base + ".log", "w") as f:
        f.write(log)

    capture = None
    if os.path.exists(CAPTURE):
        capture = base + ".mira"
        shutil.copy(CAPTURE, capture)
    return log, capture


def check_log(log, prf):
    """Problems found in a trxd log, as a list of strings (empty: a clean run)."""
    problems = []
    if "No route to host" in log:
        problems.append("No route to host: blocked by Local Network Privacy? Try --ssh")
    if "Done!" not in log:
        problems.append("trxd did not finish (no 'Done!')")
    for key in ("dropped_count", "timeout_count", "overflow_count"):
        m = re.search(rf"RX {key} = (\d+)", log)
        if m and int(m.group(1)):
            problems.append(f"RX {key} = {m.group(1)}")
    m = re.search(r"RX gaps = (\d+)", log)
    if m and int(m.group(1)):
        problems.append(f"RX gaps = {m.group(1)}")
    m = re.search(r"TX sent (\d+) pulses, (\d+) send timeouts", log)
    sent = int(m.group(1)) if m else None
    if m and int(m.group(2)):
        problems.append(f"TX send timeouts = {m.group(2)}")
    lead = int(prf * 0.05) + 2  # ACKs still in flight at stop are fine
    for ch, acks, under, seq, late in re.findall(
        r"TX ch (\d+): burst ACKs = (\d+), underflow = (\d+), seq_error = (\d+), late = (\d+)", log
    ):
        for what, v in (("underflow", under), ("seq_error", seq), ("late", late)):
            if int(v):
                problems.append(f"TX ch {ch} {what} = {v}")
        if sent is not None and sent - int(acks) > lead:
            problems.append(f"TX ch {ch}: {acks} ACKs for {sent} pulses")
    for line in log.splitlines():
        if "WARNING:" in line:
            problems.append(line.strip())
    if not re.search(r"Trigger shaper on .* status 0xa75a", log):
        problems.append("no trigger shaper (wrong FPGA image?)")
    m = re.search(r"Master clock rate: ([\d.]+) MHz", log)
    if not m:
        problems.append("no master clock rate line (did the device open?)")
    return problems


def rx_rate(log):
    m = re.search(r"RX rate ([\d.]+) Msps", log)
    if not m:
        raise RuntimeError("no 'RX rate' line in the log")
    return float(m.group(1)) * 1e6


def range_zero(log):
    """(gate 0 in whole RX samples after the waveform start, rx_delay() in exact samples).

    Gate 0 is rx_delay() rounded, so the leakage's 50% point is expected at gate
    exact - whole, within half a sample of gate 0.
    """
    m = re.search(r"RX range zero is (\d+) samples .* \(exact ([-\d.]+)\)", log)
    if not m:
        raise RuntimeError("no 'RX range zero ... (exact ...)' line in the log (rebuild trxd?)")
    return int(m.group(1)), float(m.group(2))


# endregion

# region Measurement


def rise_50(capture):
    """Gate of the 50% point of the leakage's rise, per channel (fractional RX samples).

    The pulses are averaged after removing each one's DC offset (from the far end of the
    PRT); the plateau is the median magnitude over the middle half of the pulse; the 50%
    point is interpolated linearly between the two gates around the first crossing. A
    crossing at gate 0 uses the PRT's last sample (noise, before the next pulse) as gate -1.
    """
    data, header = load(capture)
    n, nch, prt = data.shape
    width = header["tx_samps"]  # the pulse width in RX samples
    if width < 8 or width >= prt:
        raise RuntimeError(f"pulse of {width} RX samples in a PRT of {prt}: too short to measure")
    tail = slice(width + (prt - width) // 2, prt - 2)
    gates = []
    for ch in range(nch):
        x = data[:, ch, :]
        x = x - x[:, tail].mean(axis=1, keepdims=True)
        m = np.abs(x).mean(axis=0)
        plateau = np.median(m[width // 4 : 3 * width // 4])
        half = plateau / 2
        k = int(np.argmax(m > half))
        before = m[k - 1]  # k = 0 wraps to the last sample
        gates.append(k - 1 + (half - before) / (m[k] - before))
    return gates, n


# endregion

# region Steps


def preflight(pref_text):
    """Checks the link to the N310 and the build; returns False if something is off."""
    ok = True
    print("Preflight")
    for key in ("mgmt_addr", "addr"):
        addr = pref_get(pref_text, key)
        if not addr:
            continue
        r = subprocess.run(["ping", "-c", "1", "-t", "2", addr], capture_output=True)
        print(f"  ping {key} {addr}: {'ok' if r.returncode == 0 else 'NO REPLY'}")
        ok &= r.returncode == 0
    addr = pref_get(pref_text, "addr")
    if sys.platform == "darwin" and addr:
        arp = subprocess.run(["arp", "-an"], capture_output=True, text=True).stdout
        line = next((l for l in arp.splitlines() if f"({addr})" in l), "")
        permanent = "permanent" in line
        print(f"  static ARP entry for {addr}: {'ok' if permanent else 'MISSING (see README, Host Network Setup)'}")
        ok &= permanent
    # The makefile always relinks (make -q says out of date), so compare times instead
    sources = [os.path.join(d, f) for d in ("src", "include") for f in os.listdir(d)]
    current = os.path.getmtime("trxd") >= max(os.path.getmtime(s) for s in sources)
    print(f"  trxd build: {'newer than the sources' if current else 'OUT OF DATE (run make)'}")
    ok &= current
    return ok


def measure(pref_path, pref_text, args, stamp):
    """Measures rx_offset; returns it in seconds, or None."""
    print(f"Measure rx_offset ({pref_path})")
    text = pref_set(pref_text, "waveform", "rect")
    text = pref_set(text, "rx_offset", "0")
    prf = float(pref_get(text, "prf") or 2000)
    log, capture = run_trxd(text, "measure", args.duration, args.ssh, stamp)
    problems = check_log(log, prf)
    for p in problems:
        print(f"  ! {p}")
    if capture is None:
        print("  ! no capture written")
        return None
    rate = rx_rate(log)
    m = re.search(r"Master clock rate: ([\d.]+) MHz", log)
    tx_d, rx_d = pref_get(text, "tx_decimation"), pref_get(text, "rx_decimation")
    print(f"  master clock {m.group(1) if m else '?'} MHz, decimation TX {tx_d} / RX {rx_d}, RX {rate / 1e6:g} Msps")
    whole, exact = range_zero(log)
    print(f"  DUC + DDC delays {exact:.4f} RX samples, gate 0 at {whole}")
    gates, n = rise_50(capture)
    offsets = [(whole + g - exact) / rate for g in gates]
    for ch, (g, o) in enumerate(zip(gates, offsets)):
        print(f"  ch {ch}: 50% at gate {g:.3f}, {o * 1e6:.4f} us after the DUC + DDC delays")
    offset = float(np.mean(offsets))
    old = pref_get(pref_text, "rx_offset")
    print(f"  rx_offset = {offset * 1e6:.4f} us ({n} pulses; was {old})")
    if problems:
        print("  the run had problems: fix them and measure again before using this value")
        return None
    return offset


def verify(pref_path, pref_text, args, stamp):
    """Checks gate 0 at each decimation pair; returns True if all pass."""
    print(f"Verify rx_offset = {pref_get(pref_text, 'rx_offset')} ({pref_path})")
    prf = float(pref_get(pref_text, "prf") or 2000)
    ok = True
    for pair in args.decim:
        tx_d, rx_d = pair.split("/")
        text = pref_set(pref_text, "waveform", "rect")
        text = pref_set(text, "tx_decimation", tx_d)
        text = pref_set(text, "rx_decimation", rx_d)
        log, capture = run_trxd(text, f"verify-{tx_d}-{rx_d}", args.duration, args.ssh, stamp)
        problems = check_log(log, prf)
        for p in problems:
            print(f"  ! {p}")
        if capture is None:
            print(f"  {pair}: FAIL, no capture")
            ok = False
            continue
        gates, _ = rise_50(capture)
        rate = rx_rate(log)
        whole, exact = range_zero(log)
        expect = exact - whole
        errors = [g - expect for g in gates]
        passed = max(abs(e) for e in errors) <= args.tol and not problems
        ok &= passed
        detail = ", ".join(f"ch {ch} {e:+.3f} ({e / rate * 1e9:+.1f} ns)" for ch, e in enumerate(errors))
        print(
            f"  {pair}: 50% point at gate {np.mean(gates):+.3f}, expected {expect:+.3f}; off by {detail}: "
            f"{'pass' if passed else 'FAIL'}"
        )
    return ok


# endregion


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("step", choices=["preflight", "measure", "verify", "all"])
    p.add_argument("--pref", default="pref.conf", help="preference file to calibrate (default pref.conf)")
    p.add_argument("--write", action="store_true", help="measure: write rx_offset into the preference file")
    p.add_argument("--ssh", action="store_true", help="start trxd through ssh localhost")
    p.add_argument("--duration", type=float, default=10.0, help="seconds per trxd run (default 10)")
    p.add_argument("--decim", nargs="+", default=["2/8", "8/8", "2/32"], help="verify: TX/RX decimation pairs")
    p.add_argument("--tol", type=float, default=0.25, help="verify: tolerance in RX samples (default 0.25)")
    args = p.parse_args()

    if not os.path.exists("trxd") or not os.path.isdir("util"):
        sys.exit("Run from the repo root (where trxd is).")
    with open(args.pref) as f:
        pref_text = f.read()
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")

    if args.step in ("preflight", "all") and not preflight(pref_text):
        sys.exit("Preflight failed.")
    if args.step in ("measure", "all"):
        offset = measure(args.pref, pref_text, args, stamp)
        if offset is None:
            sys.exit(1)
        if args.write or args.step == "all":
            pref_text = pref_set(pref_text, "rx_offset", f"{offset:.4g}")
            with open(args.pref, "w") as f:
                f.write(pref_text)
            print(f"  wrote rx_offset = {offset:.4g} to {args.pref} (update the comment above it by hand)")
    if args.step in ("verify", "all"):
        if not verify(args.pref, pref_text, args, stamp):
            sys.exit("Verify failed.")
        print("All pairs pass.")


if __name__ == "__main__":
    main()
