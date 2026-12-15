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
