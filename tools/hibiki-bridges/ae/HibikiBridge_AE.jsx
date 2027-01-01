// Aegisub-Hibiki Bridge v1 — Adobe After Effects ScriptUI Dockable Panel
// Install: Copy to After Effects "Scripts/ScriptUI Panels/" and open via Window -> HibikiBridge_AE.jsx
// Requires: Edit -> Preferences -> Scripting & Expressions -> Allow Scripts to Write Files and Access Network

(function (thisObj) {
    function trimStr(s) {
        return String(s || "").replace(/^\s+|\s+$/g, "");
    }

    function readTextFile(path) {
        var f = new File(path);
        if (!f.exists) return null;
        f.encoding = "UTF-8";
        if (!f.open("r")) return null;
        var content = f.read();
        f.close();
        return content;
    }

    function discoverInstance() {
        var appData = $.getenv("APPDATA") || Folder.userData.fsName;
        var baseDir = appData + "/Aegisub-Hibiki";
        var instRaw = readTextFile(baseDir + "/instances.json");
        var tokRaw = readTextFile(baseDir + "/mcp_token.txt");
        var token = tokRaw ? trimStr(tokRaw) : "";
        var port = 42062;
        if (instRaw) {
            try {
                var parsed = JSON.parse(instRaw);
                if (parsed && parsed.instances && parsed.instances.length > 0) {
                    var latest = parsed.instances[parsed.instances.length - 1];
                    if (latest.port) port = latest.port;
                    if (latest.token_path) {
                        var t2 = readTextFile(latest.token_path);
                        if (t2) token = trimStr(t2);
                    }
                }
            } catch (e) {}
        }
        return { host: "127.0.0.1", port: port, token: token };
    }

    function httpRequest(host, port, token, method, path, bodyObj) {
        var body = bodyObj ? JSON.stringify(bodyObj) : "";
        var conn = new Socket();
        conn.encoding = "UTF-8";
        if (!conn.open(host + ":" + port, "UTF-8")) {
            throw new Error("Cannot connect to Aegisub-Hibiki at http://" + host + ":" + port);
        }
        var req = method + " " + path + " HTTP/1.1\r\n" +
            "Host: " + host + ":" + port + "\r\n" +
            "Connection: close\r\n" +
            "Content-Type: application/json\r\n";
        if (token) req += "Authorization: Bearer " + token + "\r\n";
        if (body.length > 0) {
            req += "Content-Length: " + body.length + "\r\n";
        }
        req += "\r\n" + body;
        conn.write(req);

        var resp = "";
        while (!conn.eof) {
            resp += conn.read(4096);
        }
        conn.close();

        var sep = resp.indexOf("\r\n\r\n");
        var payload = sep >= 0 ? resp.substring(sep + 4) : resp;
        try {
            return JSON.parse(payload);
        } catch (e) {
            return { ok: false, raw: payload };
        }
    }

    function sampleLayerTrack(comp, layer) {
        var fps = 1.0 / comp.frameDuration;
        var inFrame = Math.round(layer.inPoint * fps);
        var outFrame = Math.max(inFrame, Math.round(layer.outPoint * fps) - 1);

        var cornerPin = null;
        var fx = layer.property("ADBE Effect Parade");
        if (fx) {
            for (var i = 1; i <= fx.numProperties; i++) {
                var eff = fx.property(i);
                var mn = eff.matchName || "";
                if (mn === "ADBE Corner Pin" || mn === "CC Power Pin" || eff.name.indexOf("Corner Pin") >= 0) {
                    cornerPin = eff;
                    break;
                }
            }
        }

        if (cornerPin) {
            var cpFrames = [];
            for (var f = inFrame; f <= outFrame; f++) {
                var t = f * comp.frameDuration;
                var ul = cornerPin.property(1).valueAtTime(t, false);
                var ur = cornerPin.property(2).valueAtTime(t, false);
                var ll = cornerPin.property(3).valueAtTime(t, false);
                var lr = cornerPin.property(4).valueAtTime(t, false);
                cpFrames.push({
                    frame: f,
                    ul: [ul[0], ul[1]],
                    ur: [ur[0], ur[1]],
                    lr: [lr[0], lr[1]],
                    ll: [ll[0], ll[1]]
                });
            }
            return {
                mode: "corner_pin",
                fps: fps,
                source_width: comp.width,
                source_height: comp.height,
                start_frame: inFrame,
                reference_frame: Math.round(comp.time * fps),
                relative_mode: true,
                frames: cpFrames
            };
        }

        var tfFrames = [];
        var pProp = layer.property("ADBE Transform Group").property("ADBE Position");
        var sProp = layer.property("ADBE Transform Group").property("ADBE Scale");
        var rProp = layer.property("ADBE Transform Group").property("ADBE Rotate Z");
        for (var f2 = inFrame; f2 <= outFrame; f2++) {
            var t2 = f2 * comp.frameDuration;
            var pv = pProp.valueAtTime(t2, false);
            var sv = sProp.valueAtTime(t2, false);
            var rv = rProp ? rProp.valueAtTime(t2, false) : 0;
            tfFrames.push({
                frame: f2,
                pos: [pv[0], pv[1]],
                scale: [sv[0], sv[1]],
                rot: rv
            });
        }
        return {
            mode: "transform",
            fps: fps,
            source_width: comp.width,
            source_height: comp.height,
            start_frame: inFrame,
            reference_frame: Math.round(comp.time * fps),
            relative_mode: true,
            frames: tfFrames
        };
    }

    function buildUI(panel) {
        var win = (panel instanceof Panel) ? panel : new Window("palette", "Hibiki Bridge", undefined, { resizeable: true });
        win.orientation = "column";
        win.alignChildren = ["fill", "top"];

        var cfg = discoverInstance();
        var rowConn = win.add("group");
        rowConn.add("statictext", undefined, "Port:");
        var edPort = rowConn.add("edittext", undefined, String(cfg.port));
        edPort.characters = 6;
        var btnDetect = rowConn.add("button", undefined, "Auto");

        var rowOpts = win.add("group");
        rowOpts.add("statictext", undefined, "Target:");
        var ddTarget = rowOpts.add("dropdownlist", undefined, ["Text + \\clip", "Text Only", "\\clip Mask Only"]);
        ddTarget.selection = 0;

        var stStatus = win.add("statictext", undefined, "Ready (" + (cfg.token ? "Token loaded" : "No token") + ")");
        var btnSync = win.add("button", undefined, "Sync Frame -> Aegisub");
        var btnPull = win.add("button", undefined, "Pull Subs -> Layers");
        var btnPush = win.add("button", undefined, "Push Track -> Aegisub");

        function inferFrameOffset(comp) {
            // Auto-parse start frame from Hibiki-trimmed comp name "Hibiki_f120_192"
            var m = /Hibiki_f(\d+)_\d+/i.exec(comp ? comp.name : "");
            return m ? parseInt(m[1], 10) : 0;
        }

        function targetModeKey() {
            var idx = ddTarget.selection ? ddTarget.selection.index : 0;
            if (idx === 1) return "text_only";
            if (idx === 2) return "clip_only";
            return "text_and_clip";
        }

        btnDetect.onClick = function () {
            cfg = discoverInstance();
            edPort.text = String(cfg.port);
            try {
                var h = httpRequest(cfg.host, parseInt(edPort.text, 10), cfg.token, "GET", "/bridge/v1/health");
                stStatus.text = h.ok ? ("Connected: " + h.instance_id) : "Connection failed";
            } catch (e) {
                stStatus.text = e.message;
            }
        };

        btnSync.onClick = function () {
            var comp = app.project.activeItem;
            if (!(comp instanceof CompItem)) { stStatus.text = "Select a Comp"; return; }
            var frame = Math.round(comp.time / comp.frameDuration) + inferFrameOffset(comp);
            try {
                var r = httpRequest(cfg.host, parseInt(edPort.text, 10), cfg.token, "POST", "/bridge/v1/seek", { frame: frame });
                stStatus.text = r.ok ? ("Synced frame " + frame) : (r.error || "Seek error");
            } catch (e) { stStatus.text = e.message; }
        };

        btnPull.onClick = function () {
            var comp = app.project.activeItem;
            if (!(comp instanceof CompItem)) { stStatus.text = "Select a Comp"; return; }
            try {
                var r = httpRequest(cfg.host, parseInt(edPort.text, 10), cfg.token, "GET", "/bridge/v1/subtitles");
                if (!r.ok || !r.lines) { stStatus.text = r.error || "Pull failed"; return; }
                app.beginUndoGroup("Hibiki Pull Subtitles");
                for (var i = 0; i < r.lines.length; i++) {
                    var ln = r.lines[i];
                    var tl = comp.layers.addText(ln.plain_text || ln.text || "");
                    tl.inPoint = (ln.start_ms || 0) / 1000.0;
                    tl.outPoint = Math.max(tl.inPoint + comp.frameDuration, (ln.end_ms || 0) / 1000.0);
                    tl.name = "ASS #" + ln.row;
                }
                app.endUndoGroup();
                stStatus.text = "Imported " + r.lines.length + " lines";
            } catch (e) { stStatus.text = e.message; }
        };

        btnPush.onClick = function () {
            var comp = app.project.activeItem;
            if (!(comp instanceof CompItem) || comp.selectedLayers.length === 0) {
                stStatus.text = "Select a tracked layer";
                return;
            }
            try {
                var payload = sampleLayerTrack(comp, comp.selectedLayers[0]);
                payload.frame_offset = inferFrameOffset(comp);
                payload.target_mode = targetModeKey();
                var r = httpRequest(cfg.host, parseInt(edPort.text, 10), cfg.token, "POST", "/bridge/v1/track/apply", payload);
                stStatus.text = r.ok ? ("Applied " + r.applied_frames + " frames") : (r.error || "Apply failed");
            } catch (e) { stStatus.text = e.message; }
        };

        win.layout.layout(true);
        if (win instanceof Window) {
            win.center();
            win.show();
        }
    }

    buildUI(thisObj);
})(this);
