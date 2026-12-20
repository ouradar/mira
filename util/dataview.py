#!/usr/bin/env python3
"""
Viewer for data/rx_samples.mira, the capture trxd writes, with these buttons:

    Auto       turn auto refresh on / off (on by default, --no-auto starts with it off)
    Refresh    reload the file and redraw (run trxd again, then click this)
    <  >       show the previous / next pulse in the I/Q and power plots
    Save PNG   save what is on screen as dataview_YYYYMMDD_hhmmss.png, next to the input file

With auto refresh on, the file is reloaded on its own when trxd writes a new capture
(about every 5 s while it runs), and the pulse shown stays the same.

The window is 1920 x 1080, button bar included. The PNG is 1920 x 1080, without buttons.

File layout (little-endian): a 32 + 16 x num_channels byte header (64 for 2 channels)
    char magic[4] = "MIRA", uint32 version (1),
    int64 num_channels, int64 prt_samps (range gates per pulse), int64 tx_samps (pulse
    width in range gates), both in RX samples (TX may run at another rate),
    float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
then complex64 samples, one block per pulse:
    pulse 0: [ch0: prt_samps][ch1: prt_samps] ... [chN-1: prt_samps]
    pulse 1: ...
so it reshapes to (num_pulses, num_channels, prt_samps).

Usage:
    python3 util/dataview.py                    # view data/rx_samples.mira
    python3 util/dataview.py --pulse 3          # start at pulse 3
    python3 util/dataview.py other.mira
    python3 util/dataview.py -o                 # no window: save data/dataview_YYYYMMDD_hhmmss.png
    python3 util/dataview.py -o rx.png          # no window: save rx.png
"""

import os
import argparse
import datetime
import threading

import blib
import numpy as np
import matplotlib.pyplot as plt
from matplotlib.figure import Figure
from matplotlib.ticker import MaxNLocator
from matplotlib.widgets import Button

blib.useTheme("dark")

# Pixels = inches x dpi, so 19.2 x 10.8 in at 100 dpi gives a 1920 x 1080 canvas
FIGSIZE = (19.2, 10.8)
DPI = 100

# The first 4 bytes of every capture, and the layout versions load() can read
MAGIC = b"MIRA"
VERSIONS = (1,)


def load(path):
    """Read a trxd capture.

    Returns (data, header): data is (num_pulses, num_channels, prt_samps) complex64,
    header is a dict with num_channels, prt_samps, tx_samps, and tx_gain and rx_gain,
    which are lists with one value (dB) per channel.
    """
    with open(path, "rb") as f:
        head = f.read(8)
        if len(head) < 8:
            raise ValueError(f"{path}: header is incomplete (file still being written?)")
        if head[:4] != MAGIC:
            raise ValueError(f"{path}: not a MIRA capture (it does not start with {MAGIC.decode()})")
        version = int(np.frombuffer(head[4:], dtype="<u4")[0])
        if version not in VERSIONS:
            raise ValueError(f"{path}: capture version {version}, this viewer reads {VERSIONS}")
        ints = np.fromfile(f, dtype=np.int64, count=3)
        if ints.size < 3:
            raise ValueError(f"{path}: header is incomplete (file still being written?)")
        num_channels, prt_samps, tx_samps = (int(v) for v in ints)
        gains = np.fromfile(f, dtype=np.float64, count=2 * num_channels)
        if gains.size < 2 * num_channels:
            raise ValueError(f"{path}: header is incomplete (file still being written?)")
        samples = np.fromfile(f, dtype=np.complex64)
    header = dict(
        num_channels=num_channels,
        prt_samps=prt_samps,
        tx_samps=tx_samps,
        tx_gain=[float(g) for g in gains[:num_channels]],
        rx_gain=[float(g) for g in gains[num_channels:]],
    )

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


def describe(data, header):
    """One line about a capture: shape, pulse width and gains."""
    num_pulses, num_channels, prt_samps = data.shape
    return (
        f"{num_pulses} x {num_channels} x {prt_samps}, "
        f"pulsewidth {header['tx_samps']} samples, "
        f"TX gain {gains_str(header['tx_gain'])} dB, RX gain {gains_str(header['rx_gain'])} dB"
    )


def draw(fig, data, pulse):
    """Draw the four rows of plots for every channel into fig (a Figure or SubFigure)."""
    num_pulses, num_channels, prt_samps = data.shape
    if not 0 <= pulse < num_pulses:
        raise ValueError(f"pulse must be in [0, {num_pulses - 1}]")

    n = np.arange(prt_samps)
    power_db = 20 * np.log10(np.abs(data) + 1e-12)  # dB full scale (1.0 = 0 dBFS)
    phase_deg = np.degrees(np.angle(data))  # -180 to 180 deg

    # sharex=True gives every plot the same x limits and ticks, and hides the tick
    # labels of all but the bottom row (only the bottom row gets an xlabel below)
    axes = fig.subplots(4, num_channels, squeeze=False, sharex=True)
    # The images span gates 0 to prt_samps - 1 exactly; the line plots would add a margin
    axes[0, 0].set_xlim(0, prt_samps - 1)
    # I/Q: symmetric range around the largest A of this pulse over all channels, so the
    # channels share the same amplitude limits (the same rule as the VS Code viewer)
    amp_max = np.abs(data[pulse]).max()
    amp_max = amp_max * 1.05 if amp_max > 0 else 1.0
    for c in range(num_channels):
        x = data[pulse, c]

        # I/Q of one pulse
        ax = axes[0, c]
        ax.plot(n, x.real, label="I")
        ax.plot(n, x.imag, label="Q")
        ax.plot(n, np.abs(x), label="A")
        ax.set_title(f"Ch {c}: I/Q: Pulse {pulse}")
        ax.set_ylim(-amp_max, amp_max)
        ax.set_ylabel("Amplitude (FS)")
        ax.legend(loc="upper right", ncol=3, framealpha=0.5)
        ax.grid()

        # A-scope: power vs time of one pulse
        ax = axes[1, c]
        ax.plot(n, power_db[pulse, c])
        ax.set_title(f"Ch {c}: Power: Pulse {pulse}")
        ax.set_ylim(-90, 0)
        ax.set_ylabel("Power (dBFS)")
        ax.grid()

        # Pulse vs time image of the phase of all pulses. The phase wraps at
        # +/-180 deg, so use a cyclic colormap: both ends are the same color.
        ax = axes[2, c]
        im = ax.imshow(
            phase_deg[:, c],
            aspect="auto",
            origin="lower",
            cmap="twilight",
            extent=[0, prt_samps - 1, -0.5, num_pulses - 0.5],
            vmin=-180,
            vmax=180,
            interpolation="nearest",
        )
        ax.set_title(f"Ch {c}: Phase: All pulses")
        ax.set_ylabel("Pulse")
        ax.yaxis.set_major_locator(MaxNLocator(integer=True))  # pulse numbers are whole
        fig.colorbar(im, ax=ax, label="deg", ticks=np.arange(-180, 181, 90))

        # Pulse vs time image of all pulses
        ax = axes[3, c]
        im = ax.imshow(
            power_db[:, c],
            aspect="auto",
            origin="lower",
            cmap="viridis",
            extent=[0, prt_samps - 1, -0.5, num_pulses - 0.5],
            vmin=-96,
            vmax=0,
            interpolation="nearest",
        )
        ax.set_title(f"Ch {c}: Power: All pulses")
        ax.set_xlabel("Gate Index")
        ax.set_ylabel("Pulse")
        ax.yaxis.set_major_locator(MaxNLocator(integer=True))  # pulse numbers are whole
        fig.colorbar(im, ax=ax, label="dBFS")


def stamped_name():
    """Default PNG name: data/dataview_YYYYMMDD_hhmmss.png"""
    return datetime.datetime.now().strftime(r"data/dataview_%Y%m%d_%H%M%S.png")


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


def file_stamp(path):
    """(mtime in ns, size) of path, or None if it does not exist. Changes on every write."""
    try:
        st = os.stat(path)
    except OSError:
        return None
    return (st.st_mtime_ns, st.st_size)


class FileWatcher(threading.Thread):
    """Polls a file in the background and sets self.changed when a new version is complete.

    trxd writes a temporary file and renames it over the capture, so the file is always
    complete. A change is still reported only once the stamp (mtime, size) has stayed the
    same for one poll interval, in case the file is copied in by something less careful.

    The thread only looks at the file. matplotlib is not thread-safe: every figure must
    be drawn from the main (GUI) thread, so the viewer polls self.changed from a GUI timer
    and does the reload and redraw there.
    """

    def __init__(self, path, interval=0.5):
        # daemon=True: the program can exit without joining this thread
        super().__init__(name="file-watcher", daemon=True)
        self.path = path
        self.interval = interval
        self.changed = threading.Event()
        self.stopping = threading.Event()
        self.seen = file_stamp(path)  # the version on screen now

    def run(self):
        last = self.seen
        # wait() doubles as the sleep, and returns at once when stop() is called
        while not self.stopping.wait(self.interval):
            stamp = file_stamp(self.path)
            if stamp is not None and stamp == last and stamp != self.seen:
                self.seen = stamp
                self.changed.set()
            last = stamp

    def stop(self):
        self.stopping.set()


class Viewer:
    def __init__(self, path, pulse, auto=True):
        self.path = path
        self.pulse = pulse
        self.data = None
        self.info = ""
        self.auto = auto

        # The whole window, plots + button bar, is FIGSIZE x DPI = 1920 x 1080 pixels
        self.fig = plt.figure(figsize=FIGSIZE, dpi=DPI, layout="constrained")
        # Two subfigures: the plots on top, the button bar below (1/21 of 10.8 in, ~0.5 in).
        # Refresh and < > clear only the plot subfigure, so the buttons survive.
        self.plots, bar = self.fig.subfigures(2, 1, height_ratios=[20, 1])

        # Axes from add_axes have no grid position, so constrained layout leaves them
        # where they are. The rect is [left, bottom, width, height] in bar fractions.
        # Dark buttons: the default light gray is unreadable with the dark theme's white text
        def button(left, width, label, callback):
            b = Button(bar.add_axes([left, 0.15, width, 0.7]), label, color="0.25", hovercolor="0.4")
            b.on_clicked(lambda _: callback())
            return b

        # Keep references to the buttons: matplotlib only holds weak references
        # to callbacks, so a button that is garbage collected stops working.
        self.buttons = [
            button(0.065, 0.050, "Refresh", self.refresh),
            button(0.125, 0.020, "<", lambda: self.step(-1)),
            button(0.150, 0.020, ">", lambda: self.step(+1)),
            button(0.180, 0.050, "Save PNG", self.save),
        ]
        self.auto_button = button(0.010, 0.050, "", self.toggle_auto)
        self.buttons.append(self.auto_button)
        self.show_auto()
        self.status = bar.text(0.240, 0.5, "", va="center", fontsize=10)

        # Auto refresh: the watcher thread flags a new file, and this timer, which runs
        # in the GUI thread, picks the flag up and reloads. The watcher runs whether auto
        # is on or not; with it off the flag just stays set, so turning auto back on
        # reloads at once if the file changed in the meantime. Keep a reference to the
        # timer, or it is garbage collected and stops firing.
        self.watcher = FileWatcher(path)
        self.watcher.start()
        self.timer = self.fig.canvas.new_timer(interval=200)  # ms
        self.timer.add_callback(self.poll_watcher)
        self.timer.start()
        self.fig.canvas.mpl_connect("close_event", lambda _: self.watcher.stop())

        self.refresh()

    def poll_watcher(self):
        if self.auto and self.watcher.changed.is_set():
            self.refresh()

    def show_auto(self):
        """Label and color the Auto button for the current state (green when on)."""
        b = self.auto_button
        b.label.set_text("Auto: On" if self.auto else "Auto: Off")
        # A Button repaints itself with .color when the mouse leaves it, so set both
        b.color = "#2e6b3a" if self.auto else "0.25"
        b.hovercolor = "#3c8a4b" if self.auto else "0.4"
        b.ax.set_facecolor(b.hovercolor)  # the mouse is on it when it is clicked
        self.fig.canvas.draw_idle()

    def toggle_auto(self):
        self.auto = not self.auto
        self.show_auto()

    def set_status(self, text):
        print(text)
        self.status.set_text(text)
        self.fig.canvas.draw_idle()

    def redraw(self):
        """Draw the current pulse of the data already loaded (no file read)."""
        self.plots.clear()
        draw(self.plots, self.data, self.pulse)
        self.set_status(f"Pulse {self.pulse} of 0-{self.data.shape[0] - 1}    {self.info}")

    def refresh(self):
        # Whatever the watcher flagged is loaded now, so a manual Refresh while auto is
        # off does not leave a stale flag that would reload again when auto is turned on
        self.watcher.changed.clear()
        try:
            data, header = load(self.path)
        except (OSError, ValueError) as e:
            # Keep the old plots on screen, e.g. when trxd is still writing the file
            self.set_status(f"Reload failed: {e}")
            return
        self.data = data
        # The new file may have fewer pulses than the old one
        self.pulse = max(0, min(self.pulse, data.shape[0] - 1))

        mtime = datetime.datetime.fromtimestamp(os.path.getmtime(self.path))
        self.info = f"{self.path}: {describe(data, header)}, written {mtime:%Y-%m-%d %H:%M:%S}"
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
        path = os.path.join(folder, datetime.datetime.now().strftime("dataview_%Y%m%d_%H%M%S.png"))
        save(self.data, self.pulse, path)
        self.set_status(f"Saved {path}")


def main():
    parser = argparse.ArgumentParser(
        description="View data/rx_samples.mira with Refresh, Save PNG, pulse < > and Auto buttons"
    )
    parser.add_argument("file", nargs="?", default="data/rx_samples.mira", help="input file")
    parser.add_argument("--pulse", type=int, default=2, help="pulse to show first")
    parser.add_argument("--no-auto", action="store_true", help="start with auto refresh off")
    parser.add_argument(
        "-o",
        "--output",
        nargs="?",
        const="",
        default=None,
        help="save a PNG and exit, without opening a window " "(no name: data/dataview_YYYYMMDD_hhmmss.png)",
    )
    args = parser.parse_args()

    if args.output is not None:
        # No window: works where there is no display (MPLBACKEND=Agg in the container)
        try:
            data, header = load(args.file)
            print(f"{args.file}: {describe(data, header)}")
            path = args.output or stamped_name()
            save(data, args.pulse, path)
        except ValueError as e:
            raise SystemExit(str(e))
        print(f"Saved {path}")
        return

    viewer = Viewer(args.file, args.pulse, auto=not args.no_auto)  # noqa: F841 (keeps the buttons alive)
    plt.show()


if __name__ == "__main__":
    main()
