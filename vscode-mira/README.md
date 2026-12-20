# MIRA Capture Viewer

A VS Code extension that opens the `.mira` captures trxd writes (`data/rx_samples.mira`)
with the same four rows of plots per channel as `util/dataview.py`: I/Q and power of one
pulse, phase and power of all pulses.

- **Auto** reloads when trxd writes a new capture (on by default; it polls the file every
  second, so it works even when `files.watcherExclude` covers `data/`), **Refresh** reloads now
- **< >** or the Left / Right arrow keys step through the pulses
- **Save PNG** saves the plots as `dataview_YYYYMMDD_hhmmss.png` next to the capture
- Hover over a plot to read channel, pulse, gate, I, Q, power and phase

## Files

| File | Runs in | What it does |
|---|---|---|
| `extension.js` | extension host (Node) | Registers the custom editor for `*.mira`, reads and watches the file, sends the bytes to the page, writes PNGs |
| `media/capture.js` | webview | `parse()`: the `.mira` reader, twin of `load()` in `util/dataview.py` |
| `media/viewer.js` | webview | Draws the plots on one canvas, buttons, hover |
| `media/colormaps.js` | webview | matplotlib's viridis and twilight, generated (command inside) |

No build step and no dependencies: plain JavaScript, checked with `// @ts-check`.

## Format

Little-endian, written by `write_capture()` in `src/transceiver.cpp`:

```
char magic[4] = "MIRA", uint32 version (1)
int64 num_channels, int64 prt_samps, int64 tx_samps
float64 tx_gain[num_channels], float64 rx_gain[num_channels]   (dB)
complex64 samples[num_pulses][num_channels][prt_samps]
```

When the layout changes, bump the version in `write_capture()` and update `load()` in
`util/dataview.py` and `parse()` in `media/capture.js`.

## Install

```
cd vscode-mira
npx @vscode/vsce package --allow-missing-repository --skip-license
code --install-extension mira-capture-viewer-1.0.0.vsix
```

To work on it: open `vscode-mira/` in VS Code and press F5. To use another viewer for a
`.mira` file once: right-click it, **Open With...**.
