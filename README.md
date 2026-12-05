# evolution-copilot-pane

A GNOME Evolution (3.56+) module (`module-copilot-pane.so`) that adds a collapsible right-hand side pane showing **only** Microsoft Copilot from Outlook on the Web (`outlook.cloud.microsoft`), grounded on the currently selected email.

## Features

- **Works with both EWS and Microsoft 365 (Graph):** Resolves any Exchange email's `ConversationId` and `ParentFolderId` using Evolution's own OAuth2 token (via `ESource`) — supports Inbox, Archive, Sent Items, Drafts, Deleted Items, Junk, and custom subfolders.
- **Copilot-only display with clean transitions:** Keeps OWA laid out at a virtual 1800 px desktop width behind a clipped `GtkScrolledWindow` (so OWA's middle reading pane stays mounted alongside Copilot without narrow-mode flickering), hides OWA transitions behind a blank loading cover + `DOCUMENT_START` curtain, and promotes only `iframe[title="Copilot Chat"]` while hiding OWA's chrome and top ribbon.
- **Background pre-warming & fast in-place switching:** Quietly pre-warms OWA and the Copilot iframe 3 seconds after Evolution starts, then switches messages in-place (~0.5–1 s) via `[data-convid]` row click or `history.pushState` + `popstate` (with automatic fallback to a full reload if needed).
- **Clean Evolution integration:** Icon-only Copilot SVG button and To-Do / Calendar Bar toggle button in the Mail toolbar/headerbar (`Ctrl+Alt+C`), right-click **Open in Copilot**, automatic hide/restore of Evolution's To-Do Bar (persisted across quits/restarts), and keyboard focus isolation so Evolution shortcuts don't hijack typing in Copilot.
- **Persistent login:** Dedicated `WebKit2GTK 4.1` storage under `~/.local/share/evolution/copilot-pane/webkit/` with ITP disabled so Microsoft Entra ID sessions persist across restarts.
- **On-demand or Auto-follow:** Defaults to on-demand (click the Copilot icon / `Ctrl+Alt+C`, right-click **Open in Copilot**, or click the pane's **Sync** button), with an optional **Auto** toggle (350 ms debounce) and **Peek** toggle to inspect full OWA.
- **Runtime-editable selectors:** Override `/usr/share/evolution-copilot-pane/inject.js` or `inject.css` by placing custom copies in `~/.config/evolution/copilot-pane/` — no recompilation needed if Microsoft tweaks OWA's DOM.

## Build & Install (Ubuntu 26.04 / Evolution 3.56)

```bash
sudo apt install evolution-dev libwebkit2gtk-4.1-dev libcamel1.2-dev \
  libedataserver1.2-dev libebook1.2-dev libsoup-3.0-dev libjson-glib-dev \
  meson ninja-build

meson setup build --prefix=/usr
ninja -C build
sudo ninja -C build install
```

Restart Evolution (`evolution --force-shutdown && evolution &`) to load the module.

## Uninstall

```bash
sudo ninja -C build uninstall
```
