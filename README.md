# MIRA

[![x][release-icon]][release-link]
[![x][license-icon]][license-link]

_Middleware Interface for RadarKit Applications_

This is a work in progress.

This middleware functions like a digital transceiver daemon. It interacts with RadarKit and the USRP-N310 through UHD 4.9 to fascilate functions of a digital transceiver.

Update 2026/12/12: It can transmit, receive, and generate 4 identical trigger signals that line up with TX & RX.

## Transceiver Daemon

This is the main program of a digital transceiver. It has a transmitter, receiver, trigger, and monitor.

```
trxd

trxd --duration 10

trxd --version --duration 10
```

## Sampling Rates

The sampling rate is `master_clock_rate / decimation`, set separately for TX (`tx_decimation`) and RX (`rx_decimation`) in `pref.conf`. trxd only accepts the decimations below, the ones with a measured RX delay, and `rx_decimation` must be a whole multiple of `tx_decimation`. The values are for the default `master_clock_rate = 125e6`; the gate spacing is the range covered by one RX sample, c / (2 × rate).

| Decimation | Rate (MHz) | Sample Period (ns) | Gate Spacing (m) |
|-----------:|-----------:|-------------------:|-----------------:|
|          2 |       62.5 |                 16 |             2.40 |
|          4 |      31.25 |                 32 |             4.80 |
|          6 | 20.8333333 |                 48 |             7.20 |
|          8 |     15.625 |                 64 |             9.59 |
|         10 |       12.5 |                 80 |            11.99 |
|         12 | 10.4166667 |                 96 |            14.39 |
|         16 |     7.8125 |                128 |            19.19 |
|         20 |       6.25 |                160 |            23.98 |
|         24 |  5.2083333 |                192 |            28.78 |
|         32 |    3.90625 |                256 |            38.37 |
|         40 |      3.125 |                320 |            47.97 |
|         50 |        2.5 |                400 |            59.96 |
|         64 |   1.953125 |                512 |            76.75 |
|         80 |     1.5625 |                640 |            95.93 |
|        100 |       1.25 |                800 |           119.92 |
|        128 |  0.9765625 |               1024 |           153.49 |

## Utilities

- `util/rigol-shot.py` can be used to get a screenshot of the scope
- `util/dataview.py` to view the pulses captured by the transceiver, interactively or as a PNG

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
