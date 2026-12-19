# MIRA

[![x][release-icon]][release-link]
[![x][license-icon]][license-link]

_Middleware Interface for RadarKit Applications_

This is a work in progress.

This middleware functions like a digital transceiver daemon. It interacts with RadarKit and the USRP-N310 through UHD 4.11 to fascilate functions of a digital transceiver.

Update 2026/12/12: It can transmit, receive, and generate 4 identical trigger signals that line up with TX & RX.

## Transceiver Daemon

This is the main program of a digital transceiver. It has a transmitter, receiver, trigger, and monitor.

```
trxd

trxd --duration 10

trxd --version --duration 10
```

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

The sampling rate is `master_clock_rate / decimation`, set separately for TX (`tx_decimation`) and RX (`rx_decimation`) in `pref.conf`. trxd accepts any even decimation the FPGA can build with up to 3 half-band filters (one per factor of 2) and a CIC ratio of at most 128: any even number up to 256, multiples of 4 up to 512 and multiples of 8 up to 1024. Odd decimations are rejected, and `rx_decimation` must be a whole multiple of `tx_decimation`. The RX and trigger delays are computed for each decimation, so none needs to be measured. The table lists common choices; all but 256 were checked on the N310. The values are for the default `master_clock_rate = 125e6`; the gate spacing is the range covered by one RX sample, c / (2 × rate).

| Decimation | Rate (MHz) | Gate Spacing (m) |
|-----------:|-----------:|-----------------:|
|          2 |       62.5 |             2.40 |
|          4 |      31.25 |             4.80 |
|          6 | 20.8333333 |             7.20 |
|          8 |     15.625 |             9.59 |
|         10 |       12.5 |            11.99 |
|         12 | 10.4166667 |            14.39 |
|         16 |     7.8125 |            19.19 |
|         20 |       6.25 |            23.98 |
|         24 |  5.2083333 |            28.78 |
|         32 |    3.90625 |            38.37 |
|         40 |      3.125 |            47.97 |
|         50 |        2.5 |            59.96 |
|         64 |   1.953125 |            76.75 |
|         80 |     1.5625 |            95.93 |
|        100 |       1.25 |           119.92 |
|        128 |  0.9765625 |           153.49 |
|        256 | 0.48828125 |           306.99 |

## Utilities

- `util/rigol-shot.py` can be used to get a screenshot of the scope
- `util/dataview.py` to view the pulses captured by the transceiver, interactively or as a PNG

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
