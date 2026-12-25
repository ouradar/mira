# Roadmap

Where MIRA is going, release by release, up to the point where it hands its pulses to [RadarKit](https://github.com/ouradar/radarkit) for signal processing. This is a living document: steps after RadarKit integration, and more detail on the ones below, will be added as the work goes on.

## Done

### 0.1: A working transceiver

- `trxd` transmits pulses, receives the echoes, generates a trigger and monitors the N310's health.
- Pulse timing is counted in samples of the N310's own clock, so transmit and receive stay in step.

### 0.2: The trigger shaper

- A custom N310 FPGA image (UHD 4.11 + the front-panel GPIO fixes + a trigger shaper) drives the trigger pins.
- Up to 4 trigger windows, each with its own delay, width, pins and polarity, lined up with the RF pulse.
- The code is split into a `transceiver` class with one file per job (transmitter, receiver, trigger, monitor).
- Transmit and receive use one channel on each of the N310's two radios (ch 0 and 2), so each transmit/receive pair stays on one daughterboard.

## Next

### 0.3: The pulse schedule

The transmitter will no longer repeat a single pulse at a fixed rate. It will follow a schedule:

- **Waveform array.** Several waveforms, used in turn: pulse k uses waveform k mod N. All waveforms have the same length. A waveform may differ per channel, with a complex gain per channel.
- **Staggered PRT.** The time between pulses can alternate, in ratios such as 2:3, 3:4 or 4:5. This extends the range of speeds that can be measured without ambiguity.
- One schedule for all channels.

### 0.4: Hardware limits

- Hardware limit validation in `validate()`, coherence check
- **Hardware limits.** `trxd` refuses settings that could harm the hardware, such as a maximum pulse width and duty cycle of the SSPA. These are checked at start-up, along with the checks that are already there.

### 0.5: Fast Parameter Switch

- Timed PRF, waveform change.
- Some unit tests

### Around 0.5 to 0.7: RadarKit integration

- `trxd` hands each received pulse to RadarKit, which turns the echoes into radar products.
- The waveforms come from RadarKit; until then, `trxd` makes them itself.

## Later

To be added.
