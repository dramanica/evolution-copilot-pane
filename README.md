# evolution-copilot-pane

A GNOME Evolution (3.56+) loadable module (`module-copilot-pane.so`) that adds a collapsible right-hand side pane displaying **only** the **Microsoft Copilot** chat panel from Outlook on the Web (`outlook.cloud.microsoft`), automatically grounded on the email you are currently reading in Evolution — without showing the rest of the Outlook web interface.

---

## What It Does

1. **Resolves the active email to its Outlook Web URL:** When you open Copilot on a message in Evolution, the plugin reads the message UID from Evolution's `EMailReader`, reuses Evolution's own OAuth2 access token (`ESource`), and performs a lightweight `IdOnly` lookup (`ConversationId` and `ParentFolderId`) to build the exact `outlook.cloud.microsoft/mail/<folder>/id/<conversationId>` URL — supporting Inbox, Archive, Sent Items, Drafts, Deleted Items, Junk Email, and custom subfolders.
2. **Isolates only the Copilot side pane:** An embedded `WebKit2GTK 4.1` view runs Outlook on the Web at a virtual `1800 px` desktop width inside a clipped `GtkScrolledWindow` (so OWA's middle reading pane stays mounted alongside Copilot without narrow-mode flickering), hides loading transitions behind a blank cover + `DOCUMENT_START` curtain, opens the contextual Copilot panel once the message body has rendered, and promotes only `iframe[title="Copilot Chat"]` to fill the Evolution side pane while hiding OWA's chrome and top ribbon.
3. **Stays fast across message switches:** Quietly pre-warms Outlook Web and the Copilot iframe 3 seconds after Evolution starts, then switches messages in-place (~0.5–1 s) using OWA's `[data-convid]` row click or client-side SPA routing (`history.pushState` + `popstate`), falling back automatically to a full page reload if needed.
4. **Integrates cleanly with Evolution's UI:**
   - Icon-only **Copilot** toggle button in the Mail toolbar/headerbar (`Ctrl+Alt+C`), **View → Layout → Copilot**, and right-click **Open in Copilot**.
   - Companion **To-Do / Calendar Bar** toggle button in the toolbar; opening Copilot automatically hides the To-Do Bar and restores it when Copilot closes (persisted across quits and restarts).
   - Keyboard focus isolation so typing spaces or letters in Copilot is not intercepted by Evolution's single-key mail shortcuts.
   - Persistent `WebKit2GTK` session storage under `~/.local/share/evolution/copilot-pane/webkit/` (with ITP disabled so Microsoft Entra ID cookies persist across restarts).
   - Pane header controls: **Sync** (load currently selected email), **Auto** (optional 350 ms debounced auto-follow), **Peek** (temporarily reveal full scrollable OWA for inspection/troubleshooting), **Open in browser**, and **Close**.

---

## Supported Account Settings & Requirements

### Tested & Verified Configuration
- **Mail backend:** **Exchange Web Services (EWS)** (`evolution-ews`) configured with **Office 365 / OAuth2 (Microsoft Entra ID)** authentication (`Method=Office365` in Evolution's account settings).
  - The plugin uses Evolution's existing EWS OAuth2 token via `e_source_get_oauth2_access_token()` to send a minimal EWS `GetItem` SOAP request (`BaseShape=IdOnly`, requesting only `item:ConversationId` and `item:ParentFolderId` — no message body is fetched).
- **Outlook on the Web settings:**
  - A Microsoft 365 account with **Microsoft 365 Copilot** enabled in Outlook on the Web (`outlook.cloud.microsoft`).
  - **Conversation View enabled** in Outlook on the Web (the OWA default, where `/mail/<folder>/id/<id>` addresses threads by `ConversationId`).
- **Platform tested:** Ubuntu 26.04 LTS (Wayland), GNOME Evolution `3.56.2`, `evolution-ews` `3.56.2`, `webkit2gtk-4.1` `2.52.6`.

### Microsoft 365 (Graph) Backend — Experimental / Pending Live Test
- A **`microsoft365` (Microsoft Graph)** code path (`GET /v1.0/me/messages/{id}?$select=conversationId,parentFolderId`) is implemented in [`src/e-copilot-resolver.c`](src/e-copilot-resolver.c) ahead of Microsoft's Exchange Online EWS retirement, but has **not yet been live-tested** against an admin-authorised Graph tenant.

### Not Supported
- Standard IMAP, POP, Gmail, or local mail accounts.
- On-premises Exchange / EWS accounts using Basic or NTLM authentication instead of OAuth2.
- Tenants whose Microsoft Entra Conditional Access policies block WebKitGTK (e.g. requiring FIDO2/Edge device compliance inside the browser view).

---

## Build & Install (Ubuntu 26.04 / Evolution 3.56)

```bash
sudo apt install evolution-dev libwebkit2gtk-4.1-dev libcamel1.2-dev \
  libedataserver1.2-dev libebook1.2-dev libsoup-3.0-dev libjson-glib-dev \
  meson ninja-build

meson setup build --prefix=/usr
ninja -C build
sudo ninja -C build install
```

Restart Evolution to load the module:

```bash
evolution --force-shutdown && evolution &
```

On first use, click the **Copilot** icon in the toolbar (or press `Ctrl+Alt+C`) and complete the Microsoft 365 sign-in prompt once; your session cookies are stored under `~/.local/share/evolution/copilot-pane/webkit/`.

### Uninstall

```bash
sudo ninja -C build uninstall
```

---

## Runtime Customisation & Troubleshooting

* **Updating OWA DOM selectors without recompiling:** The plugin loads `/usr/share/evolution-copilot-pane/inject.js` and `inject.css` at runtime, and prefers user overrides placed in:
  * `~/.config/evolution/copilot-pane/inject.js`
  * `~/.config/evolution/copilot-pane/inject.css`
  If Microsoft changes OWA's DOM structure, copy those files to `~/.config/evolution/copilot-pane/` and adjust the selectors without rebuilding C code.
* **Inspecting Outlook underneath:** Click **Peek** in the Copilot pane header to temporarily show the full `1800 px` Outlook Web interface (with horizontal scrolling) to dismiss any Microsoft banners/notices or verify which email is open.
* **Diagnostic log:** Structural state transitions and timings (URL host/folder segments and DOM dimensions only — no email content or tokens) are written to `~/.local/share/evolution/copilot-pane/debug.log`.
* **Saved pane state:** Pane width, `Auto`-follow state, and To-Do Bar restore flag are stored in `~/.config/evolution/copilot-pane/state.ini`.
