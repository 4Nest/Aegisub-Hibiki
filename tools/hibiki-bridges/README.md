# Aegisub-Hibiki Bridge v1 Plugins (AE / BAE / Mocha Pro / Blender)

All host bridges communicate over loopback (`127.0.0.1`) with Bearer Token authentication using the auto-discovered instance manifest at `%APPDATA%\Aegisub-Hibiki\instances.json` and `%APPDATA%\Aegisub-Hibiki\mcp_token.txt`.

## Enable in Aegisub-Hibiki
- Enable **Bridge v1** (`Hibiki/Bridge/Enabled`) or toggle via **Automation / View -> Hibiki Service** menu.
- For subtitle/track write-back, enable `Hibiki/MCP/Allow Edit`.

## Included Host Integrations
1. **Adobe After Effects** (`ae/HibikiBridge_AE.jsx`): Copy into After Effects `Scripts/ScriptUI Panels/` and open `Window -> HibikiBridge_AE.jsx`. Supports auto-discovery, frame sync, pulling selected ASS lines into AE Text Layers, and pushing AE Transform or Corner Pin keyframes back to Aegisub-Hibiki.
2. **Better After Effects (BAE)** (`bae/hibiki_bae_connector.js`): Drop-in Node/CEP/Electron connector (`HibikiBaeClient`) for frame sync, subtitle upsert, and Transform/Corner Pin/3D camera track push.
3. **Mocha Pro**: Native zero-plugin clipboard integration directly inside Aegisub-Hibiki (`Video -> Apply Mocha / AE Track from Clipboard...`) plus Bridge `/bridge/v1/track/apply`.
4. **Blender 3.6+/4.x** (`blender/hibiki_blender_bridge.py`): Install via `Edit -> Preferences -> Add-ons -> Install...`, open `3D Viewport -> N-Panel -> Hibiki`. Supports live frame sync and 3D Active Camera planar quad projection directly into ASS `\pos/\org/\fscx/\fscy/\frx/\fry/\frz/\fax` or baked `\p1` vector drawings.
