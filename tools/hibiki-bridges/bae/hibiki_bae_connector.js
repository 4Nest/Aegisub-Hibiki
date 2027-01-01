// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Hibiki Bridge v1 — Better After Effects (BAE) Bidirectional Connector
// Works in Node.js / Electron / CEP / BAE plugin host runtimes.

const fs = require("fs");
const os = require("os");
const path = require("path");
const http = require("http");

function defaultHibikiStateDir() {
    if (process.env.AEGISUB_USER_DIR) return process.env.AEGISUB_USER_DIR;
    if (process.platform === "win32") {
        const appData = process.env.APPDATA || path.join(os.homedir(), "AppData", "Roaming");
        return path.join(appData, "Aegisub-Hibiki");
    }
    return path.join(os.homedir(), ".aegisub-hibiki");
}

function discoverActiveInstance(stateDir = defaultHibikiStateDir()) {
    const instPath = path.join(stateDir, "instances.json");
    const tokenPath = path.join(stateDir, "mcp_token.txt");
    let token = fs.existsSync(tokenPath) ? fs.readFileSync(tokenPath, "utf8").trim() : "";
    let port = 42062;
    let instanceId = null;

    if (fs.existsSync(instPath)) {
        const data = JSON.parse(fs.readFileSync(instPath, "utf8"));
        if (Array.isArray(data.instances) && data.instances.length > 0) {
            const latest = data.instances[data.instances.length - 1];
            port = latest.port || port;
            instanceId = latest.instance_id || null;
            if (latest.token_path && fs.existsSync(latest.token_path)) {
                token = fs.readFileSync(latest.token_path, "utf8").trim();
            }
        }
    }
    return { host: "127.0.0.1", port, token, instanceId };
}

class HibikiBaeClient {
    constructor(opts = {}) {
        const discovered = discoverActiveInstance(opts.stateDir);
        this.host = opts.host || discovered.host;
        this.port = opts.port || discovered.port;
        this.token = opts.token || discovered.token;
    }

    request(method, endpoint, body = null) {
        return new Promise((resolve, reject) => {
            const payload = body !== null ? JSON.stringify(body) : "";
            const headers = {
                "Content-Type": "application/json",
            };
            if (this.token) headers["Authorization"] = `Bearer ${this.token}`;
            if (payload.length > 0) headers["Content-Length"] = Buffer.byteLength(payload, "utf8");

            const req = http.request({
                hostname: this.host,
                port: this.port,
                path: endpoint,
                method,
                headers,
                timeout: 15000,
            }, (res) => {
                let raw = "";
                res.setEncoding("utf8");
                res.on("data", (chunk) => { raw += chunk; });
                res.on("end", () => {
                    try {
                        resolve(JSON.parse(raw));
                    } catch (e) {
                        resolve({ ok: false, status: res.statusCode, raw });
                    }
                });
            });
            req.on("error", reject);
            if (payload.length > 0) req.write(payload);
            req.end();
        });
    }

    health() { return this.request("GET", "/bridge/v1/health"); }
    getProject() { return this.request("GET", "/bridge/v1/project"); }
    pullSubtitles() { return this.request("GET", "/bridge/v1/subtitles"); }
    seekFrame(frame) { return this.request("POST", "/bridge/v1/seek", { frame }); }

    /** Push BAE keyframe track (transform, corner_pin, or raw AE clipboard text) to Aegisub-Hibiki. */
    pushTrack(trackPayload) {
        return this.request("POST", "/bridge/v1/track/apply", trackPayload);
    }

    /** Push BAE/3D planar 4-corner projections directly into Aegisub-Hibiki's unified ASS solver. */
    pushCameraProjection(projectionPayload) {
        return this.request("POST", "/bridge/v1/camera/project", projectionPayload);
    }

    /** Upsert subtitle lines edited in BAE back into the active Aegisub-Hibiki script. */
    upsertSubtitles(lines, commitDesc = "BAE Bridge Sync") {
        return this.request("POST", "/bridge/v1/subtitles/upsert", {
            commit_description: commitDesc,
            lines,
        });
    }
}

module.exports = {
    HibikiBaeClient,
    discoverActiveInstance,
    defaultHibikiStateDir,
};
