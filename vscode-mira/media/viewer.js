// @ts-check
// The webview page: draws a capture on one canvas, the same four rows per channel as
// draw() in util/dataview.py:
//   I/Q of one pulse, power of one pulse, phase of all pulses, power of all pulses.
// The extension (extension.js) sends the file's bytes; this page never touches the disk.
// One canvas, rather than one per plot, so Save PNG is just canvas.toDataURL().
(function () {
    // @ts-ignore: provided by VS Code inside webviews, once per page
    const vscode = acquireVsCodeApi();
    // @ts-ignore: set by media/capture.js and media/colormaps.js
    const { parse } = window.MiraCapture;
    // @ts-ignore
    const colormaps = window.MiraColormaps;

    const canvas = /** @type {HTMLCanvasElement} */ (document.getElementById("plot"));
    const ctx = /** @type {CanvasRenderingContext2D} */ (canvas.getContext("2d"));
    const statusEl = /** @type {HTMLElement} */ (document.getElementById("status"));
    const hoverEl = /** @type {HTMLElement} */ (document.getElementById("hover"));
    const autoButton = /** @type {HTMLButtonElement} */ (document.getElementById("auto"));

    // Same limits as dataview.py
    const POWER_LINE = [-90, 0]; // dBFS, A-scope
    const POWER_IMAGE = [-96, 0]; // dBFS, all pulses
    const PHASE = [-180, 180]; // deg
    const LINE_COLORS = ["#4c9be8", "#f28e2b", "#59a14f"]; // I, Q, A

    // State kept across reloads, and across VS Code restarts with vscode.setState()
    const saved = vscode.getState() || {};
    let pulse = saved.pulse ?? 2;
    let auto = saved.auto ?? true;

    /** @type {null | ReturnType<typeof derive>} */
    let cap = null;
    let info = "";
    /** @type {{c: number, row: number, x0: number, x1: number, y0: number, y1: number}[]} */
    let panels = [];

    // #region Colormaps

    /** 256 RGB triplets from a hex string in colormaps.js */
    function lut(hex) {
        const t = new Uint8Array(768);
        for (let i = 0; i < 768; i++) {
            t[i] = parseInt(hex.substr(2 * i, 2), 16);
        }
        return t;
    }
    const VIRIDIS = lut(colormaps.viridis);
    const TWILIGHT = lut(colormaps.twilight);

    // #endregion

    // #region Data

    /**
     * Parse the bytes and precompute what every redraw needs: power (dBFS) and phase
     * (deg) of every sample, and the two images of each channel at full resolution.
     * @param {Uint8Array} bytes
     */
    function derive(bytes) {
        const c = parse(bytes);
        const n = c.numPulses * c.numChannels * c.prtSamps;
        const power = new Float32Array(n);
        const phase = new Float32Array(n);
        for (let s = 0; s < n; s++) {
            const i = c.iq[2 * s];
            const q = c.iq[2 * s + 1];
            power[s] = 20 * Math.log10(Math.hypot(i, q) + 1e-12); // 1.0 = 0 dBFS
            phase[s] = (Math.atan2(q, i) * 180) / Math.PI;
        }
        const images = [];
        for (let ch = 0; ch < c.numChannels; ch++) {
            images.push({
                phase: image(c, phase, ch, PHASE, TWILIGHT),
                power: image(c, power, ch, POWER_IMAGE, VIRIDIS),
            });
        }
        return { ...c, power, phase, images };
    }

    /** Index of a sample in iq / 2, power and phase */
    function at(c, p, ch, g) {
        return (p * c.numChannels + ch) * c.prtSamps + g;
    }

    /**
     * A prtSamps x numPulses offscreen canvas, one pixel per sample, pulse 0 at the
     * bottom (origin="lower" in dataview.py). Drawn scaled into the panel on every redraw.
     */
    function image(c, values, ch, [lo, hi], table) {
        const off = document.createElement("canvas");
        off.width = c.prtSamps;
        off.height = c.numPulses;
        const octx = /** @type {CanvasRenderingContext2D} */ (off.getContext("2d"));
        const img = octx.createImageData(c.prtSamps, c.numPulses);
        for (let p = 0; p < c.numPulses; p++) {
            const row = (c.numPulses - 1 - p) * c.prtSamps;
            for (let g = 0; g < c.prtSamps; g++) {
                const v = values[at(c, p, ch, g)];
                const k = 3 * Math.max(0, Math.min(255, Math.round(((v - lo) / (hi - lo)) * 255)));
                const o = 4 * (row + g);
                img.data[o] = table[k];
                img.data[o + 1] = table[k + 1];
                img.data[o + 2] = table[k + 2];
                img.data[o + 3] = 255;
            }
        }
        octx.putImageData(img, 0, 0);
        return off;
    }

    // #endregion

    // #region Drawing

    /** Ticks at 1, 2 or 5 x 10^k steps, about n of them between lo and hi */
    function ticks(lo, hi, n) {
        const raw = (hi - lo) / Math.max(1, n);
        const mag = Math.pow(10, Math.floor(Math.log10(raw)));
        const step = [1, 2, 5, 10].map((m) => m * mag).find((s) => s >= raw) || raw;
        const out = [];
        for (let v = Math.ceil(lo / step) * step; v <= hi + step * 1e-9; v += step) {
            out.push(Math.abs(v) < step * 1e-9 ? 0 : v);
        }
        return out;
    }

    /** Short tick label: no trailing zeros, at most 3 decimals */
    function fmt(v) {
        return String(Math.round(v * 1000) / 1000);
    }

    function theme() {
        const css = getComputedStyle(document.body);
        return {
            fg: css.getPropertyValue("--vscode-editor-foreground").trim() || "#ccc",
            bg: css.getPropertyValue("--vscode-editor-background").trim() || "#1e1e1e",
            font: css.getPropertyValue("--vscode-font-family").trim() || "sans-serif",
        };
    }

    function draw() {
        const dpr = window.devicePixelRatio || 1;
        const W = canvas.clientWidth;
        const H = canvas.clientHeight;
        if (canvas.width !== Math.round(W * dpr) || canvas.height !== Math.round(H * dpr)) {
            canvas.width = Math.round(W * dpr);
            canvas.height = Math.round(H * dpr);
        }
        // Draw in CSS pixels; the canvas has dpr device pixels per CSS pixel, so it is sharp
        ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
        const t = theme();
        ctx.fillStyle = t.bg; // opaque, so the saved PNG has the theme background
        ctx.fillRect(0, 0, W, H);
        panels = [];
        if (!cap) {
            return;
        }
        const c = cap;

        // Grid of 4 rows x numChannels columns. Every panel reserves room on the right
        // for a colorbar, so the x axes of a column line up (sharex in dataview.py).
        const pad = 8;
        const xlabelH = 18;
        const titleH = 18;
        const tickH = 16;
        const left = 52;
        const right = 84;
        const colW = (W - 2 * pad) / c.numChannels;
        const rowH = (H - 2 * pad - xlabelH) / 4;
        const font = `11px ${t.font}`;
        ctx.font = font;
        ctx.lineWidth = 1;

        // I/Q: symmetric range around the largest A of this pulse over all channels, so the
        // channels share the same amplitude limits and can be compared at a glance
        let ampMax = 0;
        for (let ch = 0; ch < c.numChannels; ch++) {
            for (let g = 0; g < c.prtSamps; g++) {
                const s = at(c, pulse, ch, g);
                ampMax = Math.max(ampMax, Math.hypot(c.iq[2 * s], c.iq[2 * s + 1]));
            }
        }
        ampMax = ampMax > 0 ? ampMax * 1.05 : 1;

        for (let ch = 0; ch < c.numChannels; ch++) {
            for (let row = 0; row < 4; row++) {
                const px = pad + ch * colW;
                const py = pad + row * rowH;
                const x0 = px + left;
                const x1 = px + colW - right;
                const y0 = py + titleH;
                const y1 = py + rowH - tickH;
                if (x1 - x0 < 20 || y1 - y0 < 10) {
                    continue; // window too small
                }
                panels.push({ c: ch, row, x0, x1, y0, y1 });
                const X = (g) => x0 + (g / Math.max(1, c.prtSamps - 1)) * (x1 - x0);

                // Title
                ctx.fillStyle = t.fg;
                ctx.textAlign = "center";
                ctx.textBaseline = "alphabetic";
                ctx.font = `bold ${font}`;
                const titles = [`I/Q: Pulse ${pulse}`, `Power: Pulse ${pulse}`, "Phase: All pulses", "Power: All pulses"];
                ctx.fillText(`Ch ${ch}: ${titles[row]}`, (x0 + x1) / 2, y0 - 5);
                ctx.font = font;

                // y range and data
                let ylo, yhi, ylabel;
                if (row === 0) {
                    [ylo, yhi, ylabel] = [-ampMax, ampMax, "Amplitude (FS)"];
                } else if (row === 1) {
                    [ylo, yhi, ylabel] = [...POWER_LINE, "Power (dBFS)"];
                } else {
                    [ylo, yhi, ylabel] = [-0.5, c.numPulses - 0.5, "Pulse"];
                }
                const Y = (v) => y1 - ((v - ylo) / (yhi - ylo)) * (y1 - y0);

                ctx.save();
                ctx.beginPath();
                ctx.rect(x0, y0, x1 - x0, y1 - y0);
                ctx.clip();
                if (row <= 1) {
                    // Grid
                    ctx.strokeStyle = t.fg;
                    ctx.globalAlpha = 0.15;
                    ctx.beginPath();
                    for (const v of ticks(0, c.prtSamps - 1, (x1 - x0) / 90)) {
                        ctx.moveTo(Math.round(X(v)) + 0.5, y0);
                        ctx.lineTo(Math.round(X(v)) + 0.5, y1);
                    }
                    for (const v of ticks(ylo, yhi, (y1 - y0) / 30)) {
                        ctx.moveTo(x0, Math.round(Y(v)) + 0.5);
                        ctx.lineTo(x1, Math.round(Y(v)) + 0.5);
                    }
                    ctx.stroke();
                    ctx.globalAlpha = 1;
                    // Lines
                    const base = at(c, pulse, ch, 0);
                    if (row === 0) {
                        series((g) => c.iq[2 * (base + g)], c.prtSamps, X, Y, LINE_COLORS[0], x1 - x0);
                        series((g) => c.iq[2 * (base + g) + 1], c.prtSamps, X, Y, LINE_COLORS[1], x1 - x0);
                        series(
                            (g) => Math.hypot(c.iq[2 * (base + g)], c.iq[2 * (base + g) + 1]),
                            c.prtSamps, X, Y, LINE_COLORS[2], x1 - x0
                        );
                    } else {
                        series((g) => c.power[base + g], c.prtSamps, X, Y, LINE_COLORS[0], x1 - x0);
                    }
                } else {
                    // Nearest-neighbor scaling, like interpolation="nearest" in dataview.py
                    ctx.imageSmoothingEnabled = false;
                    const img = row === 2 ? c.images[ch].phase : c.images[ch].power;
                    ctx.drawImage(img, x0, y0, x1 - x0, y1 - y0);
                }
                ctx.restore();

                // Legend of the I/Q plot
                if (row === 0) {
                    let lx = x1 - 6;
                    ctx.textAlign = "right";
                    ctx.textBaseline = "top";
                    for (const [k, label] of [[2, "A"], [1, "Q"], [0, "I"]]) {
                        ctx.fillStyle = t.fg;
                        ctx.fillText(label, lx, y0 + 5);
                        lx -= ctx.measureText(label).width + 4;
                        ctx.strokeStyle = LINE_COLORS[k];
                        ctx.lineWidth = 2;
                        ctx.beginPath();
                        ctx.moveTo(lx - 14, y0 + 11);
                        ctx.lineTo(lx, y0 + 11);
                        ctx.stroke();
                        ctx.lineWidth = 1;
                        lx -= 22;
                    }
                }

                // Frame and ticks
                ctx.strokeStyle = t.fg;
                ctx.globalAlpha = 0.6;
                ctx.strokeRect(Math.round(x0) + 0.5, Math.round(y0) + 0.5, Math.round(x1 - x0), Math.round(y1 - y0));
                ctx.globalAlpha = 1;
                ctx.fillStyle = t.fg;
                ctx.textAlign = "center";
                ctx.textBaseline = "top";
                for (const v of ticks(0, c.prtSamps - 1, (x1 - x0) / 90)) {
                    ctx.fillText(fmt(v), X(v), y1 + 3);
                }
                ctx.textAlign = "right";
                ctx.textBaseline = "middle";
                const yt = row >= 2 ? ticks(0, c.numPulses - 1, (y1 - y0) / 25).filter(Number.isInteger) : ticks(ylo, yhi, (y1 - y0) / 30);
                for (const v of yt) {
                    ctx.fillText(fmt(v), x0 - 4, Y(v));
                }
                ctx.save();
                ctx.translate(px + 10, (y0 + y1) / 2);
                ctx.rotate(-Math.PI / 2);
                ctx.textAlign = "center";
                ctx.fillText(ylabel, 0, 0);
                ctx.restore();

                if (row >= 2) {
                    colorbar(x1 + 10, y0, y1, row === 2 ? PHASE : POWER_IMAGE, row === 2 ? TWILIGHT : VIRIDIS,
                        row === 2 ? "deg" : "dBFS", row === 2 ? [-180, -90, 0, 90, 180] : null, t.fg);
                }
                if (row === 3) {
                    ctx.textAlign = "center";
                    ctx.textBaseline = "top";
                    ctx.fillText("Gate Index", (x0 + x1) / 2, y1 + tickH + 2);
                }
            }
        }
    }

    /**
     * One line of n points. With more points than 2 per pixel, draw the min-max of the
     * samples in each pixel column instead, so narrow peaks are not lost.
     */
    function series(get, n, X, Y, color, width) {
        ctx.strokeStyle = color;
        ctx.beginPath();
        if (n <= 2 * width) {
            for (let g = 0; g < n; g++) {
                g ? ctx.lineTo(X(g), Y(get(g))) : ctx.moveTo(X(g), Y(get(g)));
            }
        } else {
            const cols = Math.ceil(width);
            for (let k = 0; k < cols; k++) {
                const g0 = Math.floor((k / cols) * n);
                const g1 = Math.max(g0 + 1, Math.floor(((k + 1) / cols) * n));
                let lo = Infinity;
                let hi = -Infinity;
                for (let g = g0; g < g1; g++) {
                    const v = get(g);
                    lo = Math.min(lo, v);
                    hi = Math.max(hi, v);
                }
                const x = X(g0);
                k ? ctx.lineTo(x, Y(lo)) : ctx.moveTo(x, Y(lo));
                ctx.lineTo(x, Y(hi));
            }
        }
        ctx.stroke();
    }

    function colorbar(x, y0, y1, [lo, hi], table, label, tickValues, fg) {
        const w = 12;
        for (let py = Math.floor(y0); py < y1; py++) {
            const k = 3 * Math.max(0, Math.min(255, Math.round(((y1 - py - 0.5) / (y1 - y0)) * 255)));
            ctx.fillStyle = `rgb(${table[k]},${table[k + 1]},${table[k + 2]})`;
            ctx.fillRect(x, py, w, Math.min(1, y1 - py));
        }
        ctx.strokeStyle = fg;
        ctx.globalAlpha = 0.6;
        ctx.strokeRect(Math.round(x) + 0.5, Math.round(y0) + 0.5, w, Math.round(y1 - y0));
        ctx.globalAlpha = 1;
        ctx.fillStyle = fg;
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        for (const v of tickValues || ticks(lo, hi, (y1 - y0) / 30)) {
            ctx.fillText(fmt(v), x + w + 4, y1 - ((v - lo) / (hi - lo)) * (y1 - y0));
        }
        ctx.save();
        ctx.translate(x + w + 42, (y0 + y1) / 2);
        ctx.rotate(-Math.PI / 2);
        ctx.textAlign = "center";
        ctx.fillText(label, 0, 0);
        ctx.restore();
    }

    // #endregion

    // #region Interaction

    function setStatus(text, error = false) {
        statusEl.textContent = text;
        statusEl.title = text;
        statusEl.classList.toggle("error", error);
    }

    function showInfo() {
        if (cap) {
            setStatus(`${info}`);
        }
    }

    function remember() {
        vscode.setState({ pulse, auto });
    }

    function step(delta) {
        if (!cap) {
            return;
        }
        const p = pulse + delta;
        if (p < 0 || p >= cap.numPulses) {
            return; // already at the first / last pulse
        }
        pulse = p;
        remember();
        draw();
        showInfo();
    }

    function showAuto() {
        autoButton.textContent = auto ? "Auto: On" : "Auto: Off";
        autoButton.classList.toggle("on", auto);
    }

    autoButton.onclick = () => {
        auto = !auto;
        showAuto();
        remember();
        vscode.postMessage({ type: "auto", auto });
    };
    /** @type {HTMLElement} */ (document.getElementById("refresh")).onclick = () => vscode.postMessage({ type: "refresh" });
    /** @type {HTMLElement} */ (document.getElementById("prev")).onclick = () => step(-1);
    /** @type {HTMLElement} */ (document.getElementById("next")).onclick = () => step(+1);
    /** @type {HTMLElement} */ (document.getElementById("save")).onclick = () => {
        if (!cap) {
            setStatus("Nothing to save", true);
            return;
        }
        vscode.postMessage({ type: "save", dataUrl: canvas.toDataURL("image/png") });
    };
    window.addEventListener("keydown", (e) => {
        if (e.key === "ArrowLeft") {
            step(-1);
        } else if (e.key === "ArrowRight") {
            step(+1);
        }
    });

    // Values under the mouse
    canvas.addEventListener("mousemove", (e) => {
        const r = canvas.getBoundingClientRect();
        const mx = e.clientX - r.left;
        const my = e.clientY - r.top;
        const p = cap && panels.find((q) => mx >= q.x0 && mx <= q.x1 && my >= q.y0 && my <= q.y1);
        if (!cap || !p) {
            hoverEl.style.display = "none";
            return;
        }
        const g = Math.round(((mx - p.x0) / (p.x1 - p.x0)) * (cap.prtSamps - 1));
        const k = p.row >= 2 ? Math.min(cap.numPulses - 1, Math.max(0, Math.floor(((p.y1 - my) / (p.y1 - p.y0)) * cap.numPulses))) : pulse;
        const s = at(cap, k, p.c, g);
        const i = cap.iq[2 * s];
        const q = cap.iq[2 * s + 1];
        hoverEl.textContent =
            `Ch ${p.c}  pulse ${k}  gate ${g}\n` +
            `I ${i.toFixed(5)}  Q ${q.toFixed(5)}\n` +
            `${cap.power[s].toFixed(1)} dBFS  ${cap.phase[s].toFixed(1)} deg`;
        hoverEl.style.display = "block";
        // Keep the box inside the window
        const bw = hoverEl.offsetWidth;
        hoverEl.style.left = `${e.clientX + 14 + bw > window.innerWidth ? e.clientX - bw - 10 : e.clientX + 14}px`;
        hoverEl.style.top = `${e.clientY + 14}px`;
    });
    canvas.addEventListener("mouseleave", () => (hoverEl.style.display = "none"));

    new ResizeObserver(() => draw()).observe(canvas);
    // VS Code changes the body class and the --vscode-* variables when the theme changes
    new MutationObserver(() => draw()).observe(document.body, { attributes: true, attributeFilter: ["class"] });

    window.addEventListener("message", (event) => {
        const msg = event.data;
        switch (msg.type) {
            case "capture":
                try {
                    cap = derive(new Uint8Array(msg.buffer));
                } catch (e) {
                    // Keep the old plots on screen
                    setStatus(`Reload failed: ${e instanceof Error ? e.message : e}`, true);
                    return;
                }
                // The new file may have fewer pulses than the old one
                pulse = Math.max(0, Math.min(pulse, cap.numPulses - 1));
                remember();
                const gains = (a) => a.map((v) => v.toFixed(1)).join(", ");
                const d = new Date(msg.mtime);
                const p2 = (n) => String(n).padStart(2, "0");
                const when = `${d.getFullYear()}-${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}`;
                info =
                    `${cap.numPulses} x ${cap.numChannels} x ${cap.prtSamps}, ` +
                    `PW ${cap.txSamps} samples, G_t ${gains(cap.txGain)} dB, ` +
                    `G_r ${gains(cap.rxGain)} dB, ${when}`;
                draw();
                showInfo();
                break;
            case "error":
                setStatus(msg.message, true);
                break;
            case "saved":
                setStatus(`Saved ${msg.path}`);
                break;
        }
    });

    // #endregion

    showAuto();
    vscode.postMessage({ type: "ready", auto });
})();
