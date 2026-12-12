# RURI

[![x][release-icon]][release-link]
[![x][license-icon]][license-link]

_RadarKit UHD Relay Interface_

This is a work in progress.

Digital transceiver daemon software to interact with RadarKit, UHD USRP-N310

Update 2026/12/12: It can transmit, receive, and generate 4 identical trigger signals that line up with TX & RX.

## Transceiver Daemon

This is the main program of a digital transceiver. It has a transmitter, receiver, trigger, and monitor.

```
trxd

trxd --duration 10

trxd --version --duration 10
```

## Utilities

- `rigol_shot.py` can be used to get a screenshot of the scope
- `plot_rx.py` to plot the first N pulses collected by the transceiver
- `view_rx.py` to view the first N pulses interactively

## Some Useful Commands

```
uhd_find_devices --args "${UHD_CUSTOM_ENV_ARGS}"


benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 0.9765625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 1.953125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 3.90625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 7.8125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 15.625e6 --rx_otw sc16 --channels 0,1
```

<!-- Link Definitions -->
[release-icon]: https://img.shields.io/github/v/release/ouradar/ruri
[release-link]: https://github.com/ouradar/ruri/releases
[license-icon]: https://img.shields.io/badge/license-MIT-red
[license-link]: https://github.com/ouradar/radarkit/blob/master/LICENSE
