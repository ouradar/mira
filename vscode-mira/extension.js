// @ts-check
// VS Code extension that opens .mira captures (written by trxd's write_capture()) in a
// custom editor. This file runs in the extension host (Node): it reads the file, watches
// it, and sends the bytes to the webview. All parsing and drawing happen in the webview,
// media/viewer.js, which is an ordinary web page inside VS Code.
const vscode = require("vscode");
const path = require("path");

/** @param {vscode.ExtensionContext} context */
function activate(context) {
    context.subscriptions.push(
        vscode.window.registerCustomEditorProvider("mira.capture", new MiraEditorProvider(context), {
            // Keep the page (pulse, Auto state, plots) when its tab is hidden, instead of
            // reloading it from scratch when the tab is shown again
            webviewOptions: { retainContextWhenHidden: true },
            supportsMultipleEditorsPerDocument: true,
        })
    );
}

/**
 * A read-only custom editor: VS Code never asks it to save or undo, it only shows the file.
 * @implements {vscode.CustomReadonlyEditorProvider}
 */
class MiraEditorProvider {
    /** @param {vscode.ExtensionContext} context */
    constructor(context) {
        this.context = context;
    }

    /** @param {vscode.Uri} uri */
    openCustomDocument(uri) {
        return { uri, dispose() {} };
    }

    /**
     * @param {vscode.CustomDocument} document
     * @param {vscode.WebviewPanel} panel
     */
    async resolveCustomEditor(document, panel) {
        const uri = document.uri;
        const media = vscode.Uri.joinPath(this.context.extensionUri, "media");
        // The page may load scripts from media/ only (localResourceRoots and the CSP below)
        panel.webview.options = { enableScripts: true, localResourceRoots: [media] };
        panel.webview.html = page(panel.webview, media);

        let auto = true; // the page's Auto button, sent with every "ready" and "auto" message
        /** @type {NodeJS.Timeout | undefined} */
        let timer;
        let last = ""; // mtime and size of the capture last sent, to tell when it changed

        const send = async () => {
            try {
                // stat before reading: if trxd replaces the file in between, the next poll
                // sees a stamp that differs from `last` and reads it again
                const stat = await vscode.workspace.fs.stat(uri);
                const bytes = await vscode.workspace.fs.readFile(uri);
                last = `${stat.mtime}:${stat.size}`;
                // readFile can return a Node Buffer, which is a view into a larger, shared
                // block of memory (byteOffset > 0). postMessage sends the whole underlying
                // ArrayBuffer, so the page would see the file at the wrong offset. Send a
                // standalone copy: an ArrayBuffer holding exactly the file. It still goes
                // to the page as binary, without a JSON copy.
                const buffer = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
                panel.webview.postMessage({ type: "capture", buffer, name: path.basename(uri.path), mtime: stat.mtime });
            } catch (e) {
                panel.webview.postMessage({ type: "error", message: String(e instanceof Error ? e.message : e) });
            }
        };

        // trxd writes a temporary file and renames it over the capture, which the watcher
        // reports as a change or a create, depending on the platform. Several events can
        // come for one write, so wait until they stop for 200 ms, then read once.
        const watcher = vscode.workspace.createFileSystemWatcher(
            new vscode.RelativePattern(vscode.Uri.joinPath(uri, ".."), path.basename(uri.path))
        );
        const changed = () => {
            if (!auto) {
                return;
            }
            clearTimeout(timer);
            timer = setTimeout(send, 200);
        };
        watcher.onDidChange(changed);
        watcher.onDidCreate(changed);

        // The watcher alone is not enough: for a file inside the workspace, VS Code serves
        // it from the workspace's own watcher, which skips every path matched by the
        // files.watcherExclude setting (a "**/data/**" there silences it without any
        // error). So also poll: a stat() per second is cheap, and a capture whose mtime or
        // size differs from the one last sent is read again.
        const poll = setInterval(async () => {
            if (!auto) {
                return;
            }
            try {
                const stat = await vscode.workspace.fs.stat(uri);
                if (`${stat.mtime}:${stat.size}` !== last) {
                    changed();
                }
            } catch {
                // the file is gone for the moment (between trxd's remove and rename): wait
            }
        }, 1000);

        panel.webview.onDidReceiveMessage(async (msg) => {
            switch (msg.type) {
                case "ready": // the page has loaded and can take a capture
                    auto = msg.auto;
                    send();
                    break;
                case "refresh":
                    send();
                    break;
                case "auto":
                    auto = msg.auto;
                    if (auto) {
                        send(); // catch up with a capture written while Auto was off
                    }
                    break;
                case "save":
                    savePng(uri, msg.dataUrl, panel.webview);
                    break;
            }
        });

        panel.onDidDispose(() => {
            clearTimeout(timer);
            clearInterval(poll);
            watcher.dispose();
        });
    }
}

/**
 * Write a PNG, sent by the page as a data: URL, next to the capture as
 * dataview_YYYYMMDD_hhmmss.png, the name util/dataview.py uses.
 * @param {vscode.Uri} uri the capture
 * @param {string} dataUrl
 * @param {vscode.Webview} webview
 */
async function savePng(uri, dataUrl, webview) {
    const d = new Date();
    const p2 = (/** @type {number} */ n) => String(n).padStart(2, "0");
    const name = `dataview_${d.getFullYear()}${p2(d.getMonth() + 1)}${p2(d.getDate())}_${p2(d.getHours())}${p2(d.getMinutes())}${p2(d.getSeconds())}.png`;
    const target = vscode.Uri.joinPath(uri, "..", name);
    try {
        await vscode.workspace.fs.writeFile(target, Buffer.from(dataUrl.split(",")[1], "base64"));
        webview.postMessage({ type: "saved", path: vscode.workspace.asRelativePath(target) });
    } catch (e) {
        webview.postMessage({ type: "error", message: `Save failed: ${e instanceof Error ? e.message : e}` });
    }
}

/**
 * The page. The Content-Security-Policy lets it run only the scripts from media/ that
 * carry this load's nonce, which is what VS Code recommends for webviews.
 * @param {vscode.Webview} webview
 * @param {vscode.Uri} media
 */
function page(webview, media) {
    const src = (/** @type {string} */ f) => webview.asWebviewUri(vscode.Uri.joinPath(media, f));
    const nonce = [...Array(32)].map(() => Math.floor(Math.random() * 36).toString(36)).join("");
    return `<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src ${webview.cspSource} data:; style-src ${webview.cspSource}; script-src 'nonce-${nonce}';">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<link rel="stylesheet" href="${src("viewer.css")}">
<title>MIRA Capture</title>
</head>
<body>
<div id="bar">
    <button id="auto" title="Reload when trxd writes a new capture">Auto: On</button>
    <button id="refresh" title="Reload the file">Refresh</button>
    <button id="prev" title="Previous pulse (Left arrow)">&lt;</button>
    <button id="next" title="Next pulse (Right arrow)">&gt;</button>
    <button id="save" title="Save the plots as dataview_YYYYMMDD_hhmmss.png next to the capture">Save PNG</button>
    <span id="status">Loading...</span>
</div>
<div id="wrap"><canvas id="plot"></canvas></div>
<div id="hover"></div>
<script nonce="${nonce}" src="${src("colormaps.js")}"></script>
<script nonce="${nonce}" src="${src("capture.js")}"></script>
<script nonce="${nonce}" src="${src("viewer.js")}"></script>
</body>
</html>`;
}

function deactivate() {}

module.exports = { activate, deactivate };
