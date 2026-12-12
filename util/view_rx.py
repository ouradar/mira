#!/usr/bin/env python3
"""
Viewer for data/rx_samples.bin with these buttons:

    Refresh    reload the file and redraw (run trxd again, then click this)
    Save PNG   save what is on screen as xy_YYYYMMDD_hhmmss.png, next to the input file
    <  >       show the previous / next pulse in the I/Q and power plots

The window is 1920 x 1080, button bar included. The plots are the same as
plot_rx.py, and so is the PNG (1920 x 1080, no buttons).

Usage:
    python3 util/view_rx.py                    # view data/rx_samples.bin
    python3 util/view_rx.py --pulse 3          # start at pulse 3
    python3 util/view_rx.py other.bin
"""

import os
import argparse
import datetime

import matplotlib.pyplot as plt
from matplotlib.widgets import Button

# load(), draw(), save(), FIGSIZE and the theme come from plot_rx.py in this folder
import plot_rx


class Viewer:
    def __init__(self, path, pulse):
        self.path = path
        self.pulse = pulse
        self.data = None
        self.info = ""

        # The whole window, plots + button bar, is FIGSIZE x DPI = 1920 x 1080 pixels
        self.fig = plt.figure(figsize=plot_rx.FIGSIZE, dpi=plot_rx.DPI, layout="constrained")
        # Two subfigures: the plots on top, the button bar below (1/21 of 10.8 in, ~0.5 in).
        # Refresh and < > clear only the plot subfigure, so the buttons survive.
        self.plots, bar = self.fig.subfigures(2, 1, height_ratios=[20, 1])

        # Axes from add_axes have no grid position, so constrained layout leaves them
        # where they are. The rect is [left, bottom, width, height] in bar fractions.
        # Dark buttons: the default light gray is unreadable with the dark theme's white text
        def button(left, width, label, callback):
            b = Button(bar.add_axes([left, 0.15, width, 0.7]), label,
                       color="0.25", hovercolor="0.4")
            b.on_clicked(lambda _: callback())
            return b

        # Keep references to the buttons: matplotlib only holds weak references
        # to callbacks, so a button that is garbage collected stops working.
        self.buttons = [
            button(0.010, 0.050, "Refresh", self.refresh),
            button(0.065, 0.050, "Save PNG", self.save),
            button(0.125, 0.020, "<", lambda: self.step(-1)),
            button(0.150, 0.020, ">", lambda: self.step(+1)),
        ]
        self.status = bar.text(0.180, 0.5, "", va="center", fontsize=10)

        self.refresh()

    def set_status(self, text):
        print(text)
        self.status.set_text(text)
        self.fig.canvas.draw_idle()

    def redraw(self):
        """Draw the current pulse of the data already loaded (no file read)."""
        self.plots.clear()
        plot_rx.draw(self.plots, self.data, self.pulse)
        self.set_status(f"Pulse {self.pulse} of 0-{self.data.shape[0] - 1}    {self.info}")

    def refresh(self):
        try:
            data, header = plot_rx.load(self.path)
        except (OSError, ValueError) as e:
            # Keep the old plots on screen, e.g. when trxd is still writing the file
            self.set_status(f"Reload failed: {e}")
            return
        self.data = data
        num_pulses, num_channels, prt_samps = data.shape
        # The new file may have fewer pulses than the old one
        self.pulse = max(0, min(self.pulse, num_pulses - 1))

        mtime = datetime.datetime.fromtimestamp(os.path.getmtime(self.path))
        self.info = (f"{self.path}: {num_pulses} x {num_channels} x "
                     f"{prt_samps}, pulsewidth {header['tx_samps']} samples, "
                     f"TX gain {plot_rx.gains_str(header['tx_gain'])} dB, "
                     f"RX gain {plot_rx.gains_str(header['rx_gain'])} dB, "
                     f"written {mtime:%Y-%m-%d %H:%M:%S}")
        self.redraw()

    def step(self, delta):
        if self.data is None:
            return
        pulse = self.pulse + delta
        if not 0 <= pulse < self.data.shape[0]:
            return  # already at the first / last pulse
        self.pulse = pulse
        self.redraw()

    def save(self):
        if self.data is None:
            self.set_status("Nothing to save")
            return
        folder = os.path.dirname(self.path) or "."
        path = os.path.join(folder, datetime.datetime.now().strftime("xy_%Y%m%d_%H%M%S.png"))
        plot_rx.save(self.data, self.pulse, path)
        self.set_status(f"Saved {path}")


def main():
    parser = argparse.ArgumentParser(
        description="View data/rx_samples.bin with Refresh, Save PNG and pulse < > buttons")
    parser.add_argument("file", nargs="?", default="data/rx_samples.bin", help="input file")
    parser.add_argument("--pulse", type=int, default=2, help="pulse to show first")
    args = parser.parse_args()

    viewer = Viewer(args.file, args.pulse)  # noqa: F841 (keeps the buttons alive)
    plt.show()


if __name__ == "__main__":
    main()
