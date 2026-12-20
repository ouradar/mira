// @ts-check
// Reads a .mira capture, the JavaScript twin of load() in util/dataview.py. Keep the two
// in step with write_capture() in src/transceiver.cpp. Layout, little-endian:
//   char magic[4] = "MIRA", uint32 version,
//   int64 num_channels, int64 prt_samps, int64 tx_samps (range gates per pulse, and the
//   pulse width in range gates: RX samples, also when TX runs at another rate),
//   float64 tx_gain[num_channels] (dB), float64 rx_gain[num_channels] (dB)
//   then complex64 samples: pulse, channel, range gate
(function (root) {
    const MAGIC = "MIRA";
    const VERSIONS = [1];

    /**
     * @typedef {object} Capture
     * @property {number} version
     * @property {number} numChannels
     * @property {number} prtSamps
     * @property {number} txSamps pulse width in range gates (RX samples)
     * @property {number[]} txGain dB, one per channel
     * @property {number[]} rxGain dB, one per channel
     * @property {number} numPulses
     * @property {Float32Array} iq interleaved I, Q; sample s = (pulse * numChannels + channel) * prtSamps + gate
     *                              is at iq[2 s] (I) and iq[2 s + 1] (Q)
     */

    /**
     * @param {Uint8Array} bytes the whole file
     * @returns {Capture}
     */
    function parse(bytes) {
        const incomplete = "header is incomplete (file still being written?)";
        if (bytes.byteLength < 8) {
            throw new Error(incomplete);
        }
        const magic = String.fromCharCode(bytes[0], bytes[1], bytes[2], bytes[3]);
        if (magic !== MAGIC) {
            // Show the first bytes, so a wrong file can be told from a bad transfer
            const head = Array.from(bytes.subarray(0, 8), (b) => b.toString(16).padStart(2, "0")).join(" ");
            throw new Error(`not a MIRA capture (it does not start with ${MAGIC}; first bytes: ${head})`);
        }
        const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
        const version = dv.getUint32(4, true);
        if (!VERSIONS.includes(version)) {
            throw new Error(`capture version ${version}, this viewer reads ${VERSIONS.join(", ")}`);
        }
        if (bytes.byteLength < 32) {
            throw new Error(incomplete);
        }
        const numChannels = Number(dv.getBigInt64(8, true));
        const prtSamps = Number(dv.getBigInt64(16, true));
        const txSamps = Number(dv.getBigInt64(24, true));
        if (numChannels < 1 || numChannels > 64 || prtSamps < 1) {
            throw new Error(`bad header: ${numChannels} channels, ${prtSamps} samples per PRT`);
        }
        const headerBytes = 32 + 16 * numChannels;
        if (bytes.byteLength < headerBytes) {
            throw new Error(incomplete);
        }
        const txGain = [];
        const rxGain = [];
        for (let c = 0; c < numChannels; c++) {
            txGain.push(dv.getFloat64(32 + 8 * c, true));
            rxGain.push(dv.getFloat64(32 + 8 * (numChannels + c), true));
        }

        const sampleBytes = bytes.byteLength - headerBytes;
        const block = numChannels * prtSamps; // complex samples per pulse
        if (sampleBytes === 0 || sampleBytes % (8 * block)) {
            throw new Error(
                `${sampleBytes / 8} samples is not a whole number of ${numChannels} x ${prtSamps} pulses (file still being written?)`
            );
        }
        const numPulses = sampleBytes / (8 * block);
        // A Float32Array view needs a 4-byte aligned start; copy the samples if it is not.
        // Float32Array uses the machine's byte order, little-endian on every host we use.
        const start = bytes.byteOffset + headerBytes;
        const iq =
            start % 4 === 0
                ? new Float32Array(bytes.buffer, start, sampleBytes / 4)
                : new Float32Array(bytes.slice(headerBytes).buffer);
        return { version, numChannels, prtSamps, txSamps, txGain, rxGain, numPulses, iq };
    }

    root.MiraCapture = { parse, MAGIC, VERSIONS };
})(typeof window !== "undefined" ? window : globalThis);
