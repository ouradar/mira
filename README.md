# MIRA

[![x][release-icon]][release-link]
[![x][license-icon]][license-link]

_Middleware Interface for RadarKit Applications_

This is a work in progress; see [ROADMAP.md](ROADMAP.md) for what comes next.

This middleware functions like a digital transceiver daemon. It interacts with RadarKit and the USRP-N310 through UHD 4.11 to fascilate functions of a digital transceiver.

## Theory of Operations

A radar works like shouting into a canyon and listening for the echo. It sends out a short burst of radio energy--a _pulse_, then listens. Anything the pulse hits, such as rain, an airplane or a building, reflects a little of it back. The longer the echo takes to return, the farther away the object is; the stronger the echo, the bigger or more reflective the object. Repeating this many times per second builds up a picture of the surroundings.

MIRA is the software that runs this shout-and-listen cycle. It runs on a computer connected to a USRP-N310, a small radio box that can both transmit and receive. Together they act as the radar's _transceiver_ (transmitter + receiver). The computer decides what to send and when; the radio box turns those numbers into real radio waves, and turns the echoes back into numbers.

The `trxd` (transceiver daemon) does four jobs at the same time:

- **Transmit.** It builds the pulse as a list of tones (_waveform_) and hands it to the USRP-N310, with an exact time at which to send it. Pulses go out at a steady rhythm, for example 2,000 times per second.
- **Receive.** The USRP-N310 always listens and streams what it hears back to the computer. The program cuts this stream into one slice per pulse, so each slice starts right when its pulse left. Position within a slice then means distance: the first samples are the nearest ranges, the last ones the farthest.
- **Trigger.** Other equipment around the radar, such as a solid-state power amplifier (SSPA) or a switch that protects the receiver, has to switch on and off in lockstep with each pulse. The USRP-N310 has a few output pins, and the program sets them to switch at chosen moments around every pulse, like a conductor cueing the orchestra.
- **Monitor.** It keeps an eye on the system: counts of pulses sent and received, any hiccups (e.g., data that arrived too late), and the transmit power. It also saves a snapshot of recent echoes to a file that can be viewed with `util/dataview.py` or the [VS Code Plugin](#vs-code-plugin).

```mermaid
flowchart LR
    PC["Host<br>(trxd)"] -->|"waveforms"| N310[USRP<br>N310]
    N310 -.->|"pulses"| PC
    N310 -->|TX| ANT[SSPA<br>Antenna]
    ANT --> |TX| TGT[Targets,<br>rain, birds, ...]
    TGT -.->|RX| ANT
    ANT -.->|RX| N310
    N310 -->|TRIG| AMP["control,<br>switches, ..."]
```

**Keeping time.** Everything depends on timing. An error of one millionth of a second in where a slice starts moves every echo by 150 meters. So the program never relies on the computer's clock for each pulse. All timing comes from a single clock inside the USRP-N310: every pulse, every received slice and every trigger is counted in ticks of that one clock, from a common starting moment. The program also accounts for the small, known delays that the radio's internal filters add, so that the start of each slice lines up with the moment the pulse actually left the antenna port.

**Staying ahead.** The computer prepares pulses about 50 milliseconds before they are due, so the USRP-N310 always has the next ones queued and never waits. It paces itself by what has been received: it only gets further ahead once the matching echoes have come back. If anything slows down, transmit and receive stay in step instead of drifting apart.

**Settings.** The radar's settings (frequency, how often to pulse, how long each pulse is, how far to listen, trigger timings, ...) are read from `pref.conf` when the program starts. Settings are never changed while it runs: changing one means stopping, applying it, and starting again, so that every pulse in a run follows the same rules.

**What comes next.** For now, the received echoes are stored and can be viewed. The next step is to hand each pulse's echoes to [RadarKit](https://github.com/ouradar/radarkit), which does the signal processing that turns them into weather or target information.

## Transceiver Daemon

This is the main program of a digital transceiver. It has a transmitter, receiver, trigger, and monitor.

```
trxd

trxd --duration 10

trxd --duration 10 --prf 2000  # override the preference file for this run (Hz)
trxd --waveform rect           # override the transmit waveform (lfm or rect)

trxd --version --duration 10
```

If a file given with `--pref` cannot be opened, `trxd` stops with an error. Without `--pref`, a missing `pref.conf` means the built-in defaults. If the transmitter, receiver or monitor fails during a run, `trxd` stops the others and exits with an error (a non-zero status and no `Done!`). Warnings are printed at every `verbose` level.

## Host Network Setup

The samples go over the N310's SFP port (`addr` in `pref.conf`, 192.168.20.2), connected to the host's `en0` with an MTU of 9000.

On a macOS host, add a static ARP entry for the SFP port. macOS forgets an ARP entry 1200 s after it learns it (`sysctl net.link.ether.inet.max_age`), and while it looks the address up again it drops most outgoing packets. The N310 then reports TX sequence errors (`S` in the log, `seq_error` in the TX counts at exit), and after one of these the burst ACKs can stop for the rest of the run. RX is not affected. A static entry never expires:

```
ping -c 1 192.168.20.2                                 # learn the N310's MAC address
arp -an -i en0 | grep 192.168.20.2                     # e.g. "at 0:80:2f:45:f5:62"
sudo arp -s 192.168.20.2 0:80:2f:45:f5:62 ifscope en0  # use the MAC address from the line above
arp -an -i en0 | grep 192.168.20.2                     # now ends with "permanent"
```

The entry is lost at reboot, so run the `arp -s` line again after every restart of the host. The MAC address belongs to the N310, so it changes only with a different unit. To remove the entry: `sudo arp -d 192.168.20.2 ifscope en0`.

Linux hosts do not need this: Linux keeps sending with the MAC address it has while it confirms the address in the background, so nothing is dropped when an entry ages. A static entry still rules out losing the N310's address if it stops answering ARP during a run. On Linux it is set with `ip` (also lost at reboot; to keep it, use the network manager's configuration):

```
sudo ip neigh replace 192.168.20.2 lladdr 00:80:2f:45:f5:62 dev <iface> nud permanent
```

## Sampling Rates

The sampling rate is `master_clock_rate / decimation`, set separately for TX (`tx_decimation`) and RX (`rx_decimation`) in `pref.conf`. trxd accepts any even decimation the FPGA can build with up to 3 half-band filters (one per factor of 2) and a CIC ratio of at most 128: any even number up to 256, multiples of 4 up to 512 and multiples of 8 up to 1024. Odd decimations are rejected, and `rx_decimation` must be a whole multiple of `tx_decimation`. The RX and trigger delays are computed for each decimation, so none needs to be measured. The table lists common choices; all but 256 were checked on the N310. The values are for the default `master_clock_rate = 125e6`; the gate spacing is the range covered by one RX sample, c / (2 × rate), and the RX bandwidth is what that rate sends from the N310 to the host on 2 channels (see [Network Bandwidth](#network-bandwidth)).

| Decimation | Rate (MHz) | Gate Spacing (m) | RX Bandwidth (Gb/s) |
|-----------:|-----------:|-----------------:|--------------------:|
|          2 |       62.5 |             2.40 |               4.000 |
|          4 |      31.25 |             4.80 |               2.000 |
|          6 | 20.8333333 |             7.20 |               1.333 |
|          8 |     15.625 |             9.59 |               1.000 |
|         10 |       12.5 |            11.99 |               0.800 |
|         12 | 10.4166667 |            14.39 |               0.667 |
|         16 |     7.8125 |            19.19 |               0.500 |
|         20 |       6.25 |            23.98 |               0.400 |
|         24 |  5.2083333 |            28.78 |               0.333 |
|         32 |    3.90625 |            38.37 |               0.250 |
|         40 |      3.125 |            47.97 |               0.200 |
|         50 |        2.5 |            59.96 |               0.160 |
|         64 |   1.953125 |            76.75 |               0.125 |
|         80 |     1.5625 |            95.93 |               0.100 |
|        100 |       1.25 |           119.92 |               0.080 |
|        128 |  0.9765625 |           153.49 |               0.063 |
|        256 | 0.48828125 |           306.99 |               0.031 |

## Network Bandwidth

The samples travel as 16-bit I + 16-bit Q (sc16, 4 bytes per sample), over the 10 GbE SFP link. The link is full duplex, so RX and TX each have their own 10 Gb/s.

- **RX (N310 → host)** streams continuously, so it depends only on `rx_decimation`: rate × 2 channels × 4 bytes. That is the column in the table above. Packets carry 2000 samples, and the CHDR, UDP, IP and Ethernet headers add about 1%.
- **TX (host → N310)** carries only the bursts; the radio fills the gaps between them with zeros by itself. Each burst is the pulse plus the padding before it (`tx_pad_samps()`, when a trigger window opens before the RF) plus a 32-sample tail. So TX = PRF × burst samples × 2 channels × 4 bytes, which depends on `prf`, `pulsewidth` and `tx_decimation`.
- **The rest is negligible**: one burst ACK per pulse per channel, flow control, and MPM on the RJ45 port, which carries a sensor read every few seconds.

For example, with `tx_decimation = 2`, `rx_decimation = 4`, `prf = 2000` and a 100 µs pulse:

| Direction | Calculation | Bandwidth |
|---|---|---:|
| RX | 31.25 MS/s × 2 channels × 4 B, + metadata | 2.02 Gb/s |
| TX | 2000/s × (79 + 6250 + 32) samples × 2 channels × 4 B, + metadata | 0.82 Gb/s |

## Trigger

The trigger comes from a trigger shaper in the FPGA, so the N310 must run our own FPGA image. That image is UHD 4.11.0.0 plus the front-panel GPIO fixes and the shaper. The stock 4.11 image cannot drive the front-panel pins from the radio, and it has no shaper: with it, trxd warns and runs without a trigger. To load our image, run this from the image's folder (`n310_HG_4.11.0.0+atrshaper4_65e42c4`, after `shasum -a 256 -c SHA256SUMS`):

```
uhd_image_loader --args "type=n3xx,mgmt_addr=192.168.21.109,fpga=HG" --fpga-path usrp_n310_fpga_HG.bit
```

The loader's own check at the end fails with a management timeout, because it only has the RJ45 address. You can ignore it.

Each time a burst starts on TX channel 0, the shaper opens up to 4 windows, A to D, each on its own front-panel pins (FP0 data[0] to [11]). In `pref.conf`, each setting lists one value per window, in the order A, B, C, D:

```
trig_window_delay  = 0, -2e-6, 0, 0               # seconds from the 50% point of the RF pulse's rising edge
trig_window_width  = pulse, pulse+4e-6, 1e-6, 0   # pulse[+-padding] follows the pulse; seconds: fixed, 0 = off
trig_window_pins   = 0x003, 0x00C, 0x030, 0x000   # bit i = data[i]; a pin belongs to one window at most
trig_window_invert = 0, 0, 0, 0                   # 1 = active low
```

With these values:

| Window | Pins | Active |
|---|---|---|
| A | 0, 1 | during the RF pulse |
| B | 2, 3 | from 2 µs before the pulse to 2 µs after it |
| C | 4, 5 | a 1 µs marker at the start of the pulse |
| D | none | off |

A width is either fixed or follows the pulse:

- A number, like `1e-6`, is a fixed width in seconds. `0` turns the window off, and its pins stay at the inactive level.
- `pulse` is the pulse width, and `pulse+4e-6` or `pulse-1e-6` adds a padding to it, so the window changes with `pulsewidth`. trxd uses the pulse the radio actually sends, `pulsewidth` rounded to whole TX samples. With delay 0 and no padding, the window closes at the 50% point of the RF's falling edge.

How the timing works:

- trxd computes each window's delay from the decimation, so the windows stay on the RF at any decimation. The only measured constant is `trig_offset`, which places the window edge at the RF's 50% point.
- A window can open before the RF. If it opens earlier than the shaper can reach by itself (about the DUC delay + 0.56 µs, 0.74 µs at decimation 2), every burst starts with zeros. The RF and the RX range gates do not move.
- Every window must close before the next pulse.
- The shaper counts overlaps (a window still open when the next burst starts), and trxd warns about them.

The trigger uses only radio 0 (TX channel 0's bursts and the FP0A pins). TX channel 2, the second channel, is on radio 1 and does not drive the trigger.

## Utilities

- `util/rigol-shot.py` captures the Rigol DS1204B screen. Optional signed front-panel steps apply before capture, scale first. `--scale -1` zooms in one step and `--offset 2` increases the displayed delay two steps (40 ns per step at 1 µs/div). Settings persist on the scope.
- `util/dataview.py` to view the pulses captured by the transceiver, interactively or as a PNG

### Center the triggering pulse

Set the Rigol DS1204B to trigger on the rising edge of CH3, connected to a window that opens at the RF rise (window A with zero delay). From the repo root, run:

```sh
python3 util/rigol-shot.py --center
python3 util/rigol-shot.py --prf 1475
python3 util/rigol-shot.py --pulsewidth 20e-6 --timebase 2e-6
```

Each command adjusts the scope and saves a PNG. The utility reads timing from `pref.conf` (or `--pref FILE`). Overrides apply only to the scope calculation. Run `trxd` separately for a live waveform.

The scope shows the pulse that caused the trigger. The delay is half the pulse width rounded to TX samples, so changing PRF alone requires no adjustment. For a 10 µs pulse, leave the scope at +5 µs and 1 µs/div across the sweep. `--prf` checks that the pulse fits in the period. The default timebase fits the pulse in up to ten divisions. Both width and timebase arguments use seconds.

Automatic positioning reads the timebase and temporary offset display from the 320 × 240 screenshot. It nudges the offset to reveal it, then checks the result after each move. If the readout is obscured or a move fails, check the scope before retrying. Completed adjustments persist.

## VS Code Plugin

`vscode-mira/` is a VS Code extension that opens `.mira` captures (`data/rx_samples.mira`) in a custom editor, with the same plots as `util/dataview.py`. It reloads by itself when trxd writes a new capture, steps through the pulses with the arrow keys, saves PNGs and shows the values under the cursor on hover.

```
cd vscode-mira
npx @vscode/vsce package --allow-missing-repository --skip-license
code --install-extension mira-capture-viewer-0.2.1.vsix
```

Then reload the VS Code window. See [vscode-mira/README.md](vscode-mira/README.md) for details.

## Some Useful Commands

```
ARGS="type=n3xx,mgmt_addr=192.168.21.109,addr=192.168.20.2,master_clock_rate=125e6"

uhd_find_devices --args "${ARGS}"


benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 0.9765625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 1.953125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 3.90625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 7.8125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 15.625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${ARGS}" --duration 5 --rx_rate 31.25e6 --rx_otw sc16 --channels 0,1
```

<!-- Link Definitions -->
[release-icon]: https://img.shields.io/github/v/release/ouradar/mira
[release-link]: https://github.com/ouradar/mira/releases
[license-icon]: https://img.shields.io/badge/license-MIT-red
[license-link]: https://github.com/ouradar/radarkit/blob/master/LICENSE
