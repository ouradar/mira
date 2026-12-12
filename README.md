# RURI
_RadarKit UHD Relay Interface_

Digital transceiver daemon software to interact with RadarKit, UHD USRP-N310

It can transmit, receive, and generate 4 identical trigger signals that line up with TX & RX. A utility `rigol_shot.py` can be used to get a screenshot of the scope; `plot_rx.py` to plot the first N pulses collected by the transceiver.

## Some Useful Commands

```
uhd_find_devices --args "${UHD_CUSTOM_ENV_ARGS}"


benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 0.9765625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 1.953125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 3.90625e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 7.8125e6 --rx_otw sc16 --channels 0,1

benchmark_rate --args "${UHD_CUSTOM_ENV_ARGS}" --duration 5 --rx_rate 15.625e6 --rx_otw sc16 --channels 0,1
```
