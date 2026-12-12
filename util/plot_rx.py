#!/usr/bin/env python3
"""
Plot data/rx_samples.bin written by trxd.

File layout (little-endian): a 24 + 16 x num_channels byte header (56 for 2 channels)
    int64 num_channels, int64 prt_samps, int64 tx_samps (samples per TX pulse),
    float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
then complex64 samples, one block per pulse:
    pulse 0: [ch0: prt_samps][ch1: prt_samps] ... [chN-1: prt_samps]
    pulse 1: ...
so it reshapes to (num_pulses, num_channels, prt_samps).

prt_samps defaults to round(prt * rate), the same integer math trxd uses
(rate = master_clock_rate / decimation = 125e6 / 64, prt = 1 ms -> 1953).

Usage:
    python3 plot_rx.py                      # show plots
    python3 plot_rx.py -o rx.png            # save instead of showing
    python3 plot_rx.py -o                   # save as data/xy_YYYYMMDD_hhmmss.png
    python3 plot_rx.py --pulse 3            # A-scope of pulse 3

For a window with Refresh, Save PNG and pulse < > buttons, use view_rx.py.
"""

import blib
import argparse
import datetime

import numpy as np
import matplotlib.pyplot as plt
from matplotlib.figure import Figure
from matplotlib.ticker import MaxNLocator

blib.useTheme("dark")

# Pixels = inches x dpi, so 19.2 x 10.8 in at 100 dpi gives a 1920 x 1080 canvas
FIGSIZE = (19.2, 10.8)
DPI = 100

def load(path):
    """Read a trxd capture.

    Returns (data, header): data is (num_pulses, num_channels, prt_samps) complex64,
    header is a dict with num_channels, prt_samps, tx_samps, and tx_gain and rx_gain,
    which are lists with one value (dB) per channel.
    """
    with open(path, "rb") as f:
        ints = np.fromfile(f, dtype=np.int64, count=3)
        if ints.size < 3:
            raise ValueError(f"{path}: header is incomplete (file still being written?)")
        num_channels, prt_samps, tx_samps = (int(v) for v in ints)
        gains = np.fromfile(f, dtype=np.float64, count=2 * num_channels)
        if gains.size < 2 * num_channels:
            raise ValueError(f"{path}: header is incomplete (file still being written?)")
        samples = np.fromfile(f, dtype=np.complex64)
    header = dict(num_channels=num_channels, prt_samps=prt_samps, tx_samps=tx_samps,
                  tx_gain=[float(g) for g in gains[:num_channels]],
                  rx_gain=[float(g) for g in gains[num_channels:]])

    block = num_channels * prt_samps
    if block == 0 or samples.size % block:
        raise ValueError(
            f"{path}: {samples.size} samples is not a whole number of "
            f"{num_channels} x {prt_samps} pulses (file still being written?)"
        )
    return samples.reshape(-1, num_channels, prt_samps), header


def gains_str(gains):
    """Per-channel gains as text, e.g. "6.0, 6.5"."""
    return ", ".join(f"{g:.1f}" for g in gains)


def draw(fig, data, pulse):
    """Draw the four rows of plots for every channel into fig (a Figure or SubFigure)."""
    num_pulses, num_channels, prt_samps = data.shape
    if not 0 <= pulse < num_pulses:
        raise ValueError(f"pulse must be in [0, {num_pulses - 1}]")

    n = np.arange(prt_samps)
    power_db = 20 * np.log10(np.abs(data) + 1e-12)  # dB full scale (1.0 = 0 dBFS)
    phase_deg = np.degrees(np.angle(data))           # -180 to 180 deg

    # sharex=True gives every plot the same x limits and ticks, and hides the tick
    # labels of all but the bottom row (only the bottom row gets an xlabel below)
    axes = fig.subplots(4, num_channels, squeeze=False, sharex=True)
    # The images span gates 0 to prt_samps - 1 exactly; the line plots would add a margin
    axes[0, 0].set_xlim(0, prt_samps - 1)
    for c in range(num_channels):
        x = data[pulse, c]

        # I/Q of one pulse
        ax = axes[0, c]
        ax.plot(n, x.real, label="I")
        ax.plot(n, x.imag, label="Q")
        ax.plot(n, np.abs(x), label="A")
        ax.set_title(f"Ch {c}: I/Q: Pulse {pulse}")
        ax.set_ylabel("Amplitude (FS)")
        ax.legend(loc="upper right", ncol=3, framealpha=0.5)
        ax.grid()

        # A-scope: power vs time of one pulse
        ax = axes[1, c]
        ax.plot(n, power_db[pulse, c])
        ax.set_title(f"Ch {c}: Power: Pulse {pulse}")
        ax.set_ylim(-96, 0)
        ax.set_ylabel("Power (dBFS)")
        ax.grid()

        # Pulse vs time image of the phase of all pulses. The phase wraps at
        # +/-180 deg, so use a cyclic colormap: both ends are the same color.
        ax = axes[2, c]
        im = ax.imshow(phase_deg[:, c], aspect="auto", origin="lower", cmap="twilight",
                       extent=[0, prt_samps - 1, -0.5, num_pulses - 0.5],
                       vmin=-180, vmax=180, interpolation='nearest')
        ax.set_title(f"Ch {c}: Phase: All pulses")
        ax.set_ylabel("Pulse")
        ax.yaxis.set_major_locator(MaxNLocator(integer=True))  # pulse numbers are whole
        fig.colorbar(im, ax=ax, label="deg", ticks=np.arange(-180, 181, 90))

        # Pulse vs time image of all pulses
        ax = axes[3, c]
        im = ax.imshow(power_db[:, c], aspect="auto", origin="lower", cmap="viridis",
                       extent=[0, prt_samps - 1, -0.5, num_pulses - 0.5],
                       vmin=-96, vmax=0, interpolation='nearest')
        ax.set_title(f"Ch {c}: Power: All pulses")
        ax.set_xlabel("Gate Index")
        ax.set_ylabel("Pulse")
        ax.yaxis.set_major_locator(MaxNLocator(integer=True))  # pulse numbers are whole
        fig.colorbar(im, ax=ax, label="dBFS")


def stamped_name():
    """Default PNG name: data/xy_YYYYMMDD_hhmmss.png"""
    return datetime.datetime.now().strftime(r"data/xy_%Y%m%d_%H%M%S.png")


def save(data, pulse, path):
    """Render to a new off-screen 1920 x 1080 figure and save it as PNG."""
    # matplotlib.figure.Figure (not plt.figure) is not attached to any window,
    # so this works while a viewer window is open and leaves no figure behind.
    fig = Figure(figsize=FIGSIZE, dpi=DPI, layout="constrained")
    draw(fig, data, pulse)
    # Save at the figure dpi (100) and without cropping, so the PNG is 1920 x 1080
    # whatever savefig.dpi or savefig.bbox the theme sets
    # (bbox_inches=None would fall back to the theme; the full figure box does not)
    fig.savefig(path, dpi="figure", bbox_inches=fig.bbox_inches)


def main():
    parser = argparse.ArgumentParser(description="Plot data/rx_samples.bin from trxd")
    parser.add_argument("file", nargs="?", default="data/rx_samples.bin", help="input file")
    parser.add_argument("--verbose", "-v", action="count", default=0, help="increase verbosity")
    parser.add_argument("--pulse", type=int, default=2, help="pulse to show in the A-scope")
    parser.add_argument("-o", "--output", nargs="?", const="", default=None,
                        help="save figure to this file instead of showing it "
                             "(no name: data/xy_YYYYMMDD_hhmmss.png)")
    args = parser.parse_args()

    try:
        data, header = load(args.file)
        num_pulses, num_channels, prt_samps = data.shape
        print(f"{args.file}: {num_pulses} x {num_channels} x {prt_samps}, "
              f"pulsewidth {header['tx_samps']} samples, "
              f"TX gain {gains_str(header['tx_gain'])} dB, RX gain {gains_str(header['rx_gain'])} dB")

        if args.output is not None:
            path = args.output or stamped_name()
            save(data, args.pulse, path)
            print(f"Saved {path}")
        else:
            fig = plt.figure(figsize=FIGSIZE, dpi=DPI, layout="constrained")
            draw(fig, data, args.pulse)
            plt.show()
    except ValueError as e:
        raise SystemExit(str(e))


if __name__ == "__main__":
    main()
