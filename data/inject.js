/* Runtime-editable OWA Copilot controller script.
 * User override path: ~/.config/evolution/copilot-pane/inject.js
 *
 * Exposes window.__evoCopilot API called from EvoCopilotPane (C):
 *   - setPaneWidth(px)
 *   - setPeekMode(bool)
 *   - startIsolation(paneWidthPx)
 *
 * Posts status objects back to C via:
 *   window.webkit.messageHandlers.evoCopilot.postMessage({ state, detail })
 */
(function () {
  if (window.__evoCopilot) return;

  const MARK_ATTR = 'data-evo-copilot-promoted';
  const ANC_ATTR = 'data-evo-copilot-ancestor';
  const BODY_CLASS = 'evo-copilot-isolated';
  const LOADING_CLASS = 'evo-copilot-loading';

  const AUTH_HOST_RE = /(^|\.)(login\.microsoftonline\.com|login\.live\.com|login\.microsoft\.com|shibboleth|adfs|okta\.com|duosecurity\.com)$/i;
  const SILENT_SSO_HOST_RE = /(^|\.)device\.login\.microsoftonline\.com$/i;
  const OWA_HOST_RE = /(^|\.)(outlook\.cloud\.microsoft|outlook\.office\.com|outlook\.office365\.com)$/i;

  // Immediately curtain OWA at DOCUMENT_START so OWA chrome never flashes during load/switch
  if (OWA_HOST_RE.test(location.hostname || '')) {
    document.documentElement.classList.add(LOADING_CLASS);
  }

  let pollTimer = null;
  let attempts = 0;
  let peekMode = false;
  let paneWidth = 460;
  let msgReadySince = 0;
  let clickedButtonAt = 0;
  let desiredPath = '';
  let repushedAt = 0;
  let prewarmMode = false;

  function currentReadingPaneSig() {
    const body = document.querySelector('[aria-label="Message body"]');
    const rp = document.querySelector('#ReadingPaneContainerId');
    const subj = rp ? rp.querySelector('[role="heading"], h1, h2, [aria-label*="Subject" i]') : null;
    const bLen = body ? (body.innerText || '').length : 0;
    const bHead = body ? (body.innerText || '').slice(0, 64) : '';
    const sTxt = subj ? (subj.innerText || '').slice(0, 64) : '';
    return bLen + '|' + sTxt + '|' + bHead;
  }

  function extractConvIdFromPath(pathname) {
    const m = (pathname || '').match(/\/id\/([^/?#]+)/i);
    if (!m) return '';
    try { return decodeURIComponent(m[1]); } catch (_) { return m[1]; }
  }

  function findRowByConvId(convId) {
    if (!convId) return null;
    try {
      const exact = document.querySelector('[data-convid="' + CSS.escape(convId) + '"]');
      if (exact) return exact;
    } catch (_) {}
    // Fallback: scan role="option"[data-convid]
    const rows = document.querySelectorAll('[data-convid]');
    for (const r of rows) {
      if (r.getAttribute('data-convid') === convId) return r;
    }
    return null;
  }

  function post(state, detail) {
    try {
      if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.evoCopilot) {
        window.webkit.messageHandlers.evoCopilot.postMessage(
          JSON.stringify({ state: state, detail: detail || '' })
        );
      }
    } catch (_) {}
  }

  function clearIsolation() {
    document.documentElement.classList.remove(BODY_CLASS);
    document.documentElement.classList.remove(LOADING_CLASS);
    document.body && document.body.classList.remove(BODY_CLASS);
    document.querySelectorAll('[' + MARK_ATTR + ']').forEach(el => el.removeAttribute(MARK_ATTR));
    document.querySelectorAll('[' + ANC_ATTR + ']').forEach(el => el.removeAttribute(ANC_ATTR));
  }

  function findCopilotIframe() {
    return (
      document.querySelector('iframe[title="Copilot Chat"]') ||
      document.querySelector('iframe[id*="copilotSidePanel"]')
    );
  }

  function findCopilotButton() {
    // IMPORTANT: Do NOT match generic [aria-label*="Copilot"] because the left app rail
    // has a standalone "Copilot Chat" button (#b5abf2ae-...) which opens ungrounded chat!
    // Only match the contextual Outlook Copilot side-pane trigger button.
    return (
      document.querySelector('#copilot-dab-main-button') ||
      document.querySelector('button[aria-label="Chat with Copilot"]')
    );
  }

  function isSelectPromptShowing() {
    const main = document.querySelector('[role="main"]');
    if (!main) return true;
    const txt = (main.innerText || '').trim();
    if (!txt) return true;
    if (txt.length < 180 && /select an item to read/i.test(txt)) return true;
    return false;
  }

  function extractFolderFromPath(pathname) {
    const m = (pathname || '').match(/^\/mail\/([^/?#]+)/i);
    return m ? m[1] : '';
  }

  function isMessageRenderedInReadingPane() {
    if (isSelectPromptShowing()) return '';
    // Strictly require the actual email message body (never match empty reading-pane header chrome!)
    const selectors = [
      '[aria-label="Message body"]',
      '#ReadingPaneContainerId [aria-label="Email message"] [role="document"]',
      '#ReadingPaneContainerId [role="document"]',
    ];
    for (const sel of selectors) {
      const el = document.querySelector(sel);
      if (el) {
        const r = el.getBoundingClientRect();
        if (r.width >= 150 && r.height >= 40) return sel;
      }
    }
    return '';
  }

  function collectDiagnostics() {
    const rp = document.querySelector('#ReadingPaneContainerId') || document.querySelector('[aria-label="Reading Pane"]');
    const rpR = rp ? rp.getBoundingClientRect() : null;
    const body = document.querySelector('[aria-label="Message body"]');
    const bodyR = body ? body.getBoundingClientRect() : null;
    const selRow = document.querySelector('[role="option"][aria-selected="true"], [aria-selected="true"]');
    const copilotBtns = Array.from(document.querySelectorAll('button[aria-label*="copilot" i], button[aria-label*="summar" i], [id*="copilot" i]'))
      .filter(el => el.tagName === 'BUTTON')
      .map(el => ({
        id: el.id || '',
        label: (el.getAttribute('aria-label') || '').slice(0, 60),
        w: Math.round(el.getBoundingClientRect().width),
        x: Math.round(el.getBoundingClientRect().x),
      }))
      .slice(0, 10);
    return JSON.stringify({
      vw: window.innerWidth,
      path: location.pathname.split('/').slice(0, 4).join('/'),
      rpW: rpR ? Math.round(rpR.width) : 0,
      rpH: rpR ? Math.round(rpR.height) : 0,
      bodyW: bodyR ? Math.round(bodyR.width) : 0,
      bodyH: bodyR ? Math.round(bodyR.height) : 0,
      hasSelectedRow: !!selRow,
      copilotBtns,
    });
  }

  function promoteIframe(iframe) {
    clearIsolation();
    document.documentElement.style.setProperty('--evo-pane-width', paneWidth + 'px');
    iframe.setAttribute(MARK_ATTR, '1');
    let p = iframe.parentElement;
    while (p && p !== document.documentElement) {
      p.setAttribute(ANC_ATTR, '1');
      p = p.parentElement;
    }
    document.documentElement.classList.add(BODY_CLASS);
    document.body.classList.add(BODY_CLASS);
    window.scrollTo(0, 0);
  }

  function stopPolling() {
    if (pollTimer) {
      clearTimeout(pollTimer);
      pollTimer = null;
    }
  }

  function tick() {
    pollTimer = null;
    if (peekMode) return;

    const host = location.hostname || '';
    if (SILENT_SSO_HOST_RE.test(host)) {
      // Transient device SSO bounce — keep loading cover up unless it stalls
      if (attempts < 10) {
        attempts++;
        pollTimer = setTimeout(tick, 400);
        return;
      }
      clearIsolation();
      post('auth', host);
      return;
    }
    if (AUTH_HOST_RE.test(host)) {
      clearIsolation();
      post('auth', host);
      return;
    }
    if (!OWA_HOST_RE.test(host)) {
      // Intermediate redirect (e.g. Microsoft SSO handoff)
      if (attempts < 40) {
        attempts++;
        pollTimer = setTimeout(tick, 500);
      } else {
        clearIsolation();
        post('auth', host);
      }
      return;
    }

    const now = Date.now();

    // Pre-warm mode: boot OWA + Copilot iframe quietly in the background while pane is hidden
    if (prewarmMode) {
      const btn = findCopilotButton();
      if (!btn) {
        if (attempts < 100) {
          attempts++;
          pollTimer = setTimeout(tick, 300);
        }
        return;
      }
      const iframe = findCopilotIframe();
      const ir = iframe ? iframe.getBoundingClientRect() : null;
      // When pre-warming inside a hidden GTK widget, viewport may be 0x0 until first shown
      const iframeReady = !!(iframe && (window.innerWidth === 0 || (ir && ir.width >= 100 && ir.height >= 100)));
      if (!iframeReady) {
        if (!clickedButtonAt || now - clickedButtonAt > 6000) {
          clickedButtonAt = now;
          btn.click();
        }
        if (attempts < 120) {
          attempts++;
          pollTimer = setTimeout(tick, 300);
        }
        return;
      }
      promoteIframe(iframe);
      prewarmMode = false;
      post('prewarmed', 'OWA + Copilot pre-warmed (vw=' + window.innerWidth + ')');
      return;
    }

    // Step 1: Wait for message reading pane body to finish rendering before opening Copilot
    const btn = findCopilotButton();
    const matchedSel = isMessageRenderedInReadingPane();
    const msgReady = !!matchedSel;

    // If OWA booted into the folder root and stripped /id/<convId> (leaving bodyW=0),
    // re-push the target conversation path via OWA's live SPA router once the UI has mounted!
    if (btn && !msgReady && desiredPath && (!repushedAt || now - repushedAt > 3500)) {
      const wantConv = extractConvIdFromPath(desiredPath);
      const curConv = extractConvIdFromPath(location.pathname);
      if (wantConv && (curConv !== wantConv || attempts >= 8)) {
        repushedAt = now;
        const row = findRowByConvId(wantConv);
        if (row) {
          row.click();
          post('loading', 'Selecting email in Outlook...');
        } else {
          try {
            if (curConv === wantConv) {
              // OWA booted on the deep link but left the reading pane empty, and it
              // ignores a push to the URL it is already on: bounce through the folder
              // root so that its router sees a real change of conversation.
              const folderPath = desiredPath.replace(/\/id\/.*$/, '');
              window.history.pushState(null, '', folderPath);
              window.dispatchEvent(new PopStateEvent('popstate'));
              setTimeout(function () {
                window.history.pushState(null, '', desiredPath);
                window.dispatchEvent(new PopStateEvent('popstate'));
              }, 500);
            } else {
              window.history.pushState(null, '', desiredPath);
              window.dispatchEvent(new PopStateEvent('popstate'));
            }
            post('loading', 'Opening target email in Outlook...');
          } catch (_) {}
        }
      }
    }

    if (msgReady && !msgReadySince) {
      msgReadySince = now;
    }

    // Wait 750ms after the real Message body mounts so OWA registers active message context.
    // Never short-circuit via attempts limit right after a re-push — give the email body time to render!
    const repushSettled = !repushedAt || (now - repushedAt >= 4500);
    const waitedEnoughForMsg =
      (msgReadySince && now - msgReadySince >= 750) || (attempts >= 75 && repushSettled);

    if (!btn || !waitedEnoughForMsg) {
      if (attempts < 110) {
        attempts++;
        post('loading', msgReady
          ? 'Settling email context...'
          : (isSelectPromptShowing() ? 'Waiting for email to open in Outlook...' : 'Loading email in Outlook...'));
        pollTimer = setTimeout(tick, 200);
      } else {
        post('timeout', 'Timed out waiting for Outlook message & Copilot button. ' + collectDiagnostics());
      }
      return;
    }

    // Step 2: Check if Copilot iframe is already visible
    const iframe = findCopilotIframe();
    const ir = iframe ? iframe.getBoundingClientRect() : null;
    const iframeVisible = !!(iframe && ir && ir.width >= 100 && ir.height >= 100);

    if (!iframeVisible) {
      // Click contextual #copilot-dab-main-button AT MOST ONCE every 6 seconds
      if (!clickedButtonAt || now - clickedButtonAt > 6000) {
        clickedButtonAt = now;
        btn.click();
        post('loading', 'Opening contextual Copilot panel...');
      }
      if (attempts < 100) {
        attempts++;
        pollTimer = setTimeout(tick, 200);
      } else {
        post('timeout', 'Copilot panel did not open. ' + collectDiagnostics());
      }
      return;
    }

    // Step 3: Promote ONLY the Copilot iframe
    const diag = collectDiagnostics();
    promoteIframe(iframe);
    post('ready', 'sel=' + matchedSel + ' clicked=' + !!clickedButtonAt + ' diag=' + diag);
  }

  window.__evoCopilot = {
    setPaneWidth: function (px) {
      if (typeof px === 'number' && px >= 280) {
        paneWidth = Math.round(px);
        document.documentElement.style.setProperty('--evo-pane-width', paneWidth + 'px');
        if (!peekMode) window.scrollTo(0, 0);
      }
    },
    setPeekMode: function (enabled) {
      peekMode = !!enabled;
      if (peekMode) {
        stopPolling();
        clearIsolation();
        post('peek', 'Showing full Outlook');
      } else {
        this.startIsolation(paneWidth);
      }
    },
    startPrewarm: function (px) {
      if (typeof px === 'number' && px >= 280) paneWidth = Math.round(px);
      prewarmMode = true;
      peekMode = false;
      stopPolling();
      if (OWA_HOST_RE.test(location.hostname || '')) {
        document.documentElement.classList.add(LOADING_CLASS);
      }
      attempts = 0;
      clickedButtonAt = 0;
      pollTimer = setTimeout(tick, 400);
    },
    startIsolation: function (px, targetUrl) {
      if (typeof px === 'number' && px >= 280) paneWidth = Math.round(px);
      if (targetUrl) {
        try { desiredPath = new URL(targetUrl).pathname; } catch (_) { desiredPath = ''; }
      }
      prewarmMode = false;
      peekMode = false;
      stopPolling();
      if (OWA_HOST_RE.test(location.hostname || '')) {
        document.documentElement.classList.add(LOADING_CLASS);
      }
      attempts = 0;
      msgReadySince = 0;
      clickedButtonAt = 0;
      repushedAt = 0;
      pollTimer = setTimeout(tick, 200);
    },
    navigateFast: function (targetUrl, px) {
      if (typeof px === 'number' && px >= 280) paneWidth = Math.round(px);
      prewarmMode = false;
      stopPolling();

      if (!OWA_HOST_RE.test(location.hostname || '')) {
        post('fallback_reload', 'not_on_owa');
        return;
      }

      let targetPath = '';
      try {
        targetPath = new URL(targetUrl).pathname;
      } catch (_) {
        post('fallback_reload', 'bad_url');
        return;
      }
      desiredPath = targetPath;

      const targetConvId = extractConvIdFromPath(targetPath);
      const currentConvId = extractConvIdFromPath(location.pathname);
      const targetFolder = extractFolderFromPath(targetPath);
      const currentFolder = extractFolderFromPath(location.pathname);
      const crossFolder = !!(targetFolder && currentFolder && targetFolder.toLowerCase() !== currentFolder.toLowerCase());

      // Already on the exact target conversation with body mounted!
      if (targetConvId && currentConvId === targetConvId && isMessageRenderedInReadingPane()) {
        const iframe = findCopilotIframe();
        if (iframe) {
          if (!peekMode) promoteIframe(iframe);
          post('ready', 'fast=same-conv');
          return;
        }
      }

      const prevSig = currentReadingPaneSig();
      const t0 = Date.now();
      let method = '';
      let repushedCross = false;

      // Tier 1: Click matching [data-convid] row directly in the live OWA message list
      const row = !crossFolder ? findRowByConvId(targetConvId) : null;
      if (row) {
        method = 'row-click';
        row.click();
      } else {
        // Tier 2: Client-side SPA router via pushState + popstate
        method = crossFolder ? 'pushState-cross' : 'pushState';
        try {
          window.history.pushState(null, '', targetPath);
          window.dispatchEvent(new PopStateEvent('popstate'));
        } catch (_) {
          post('fallback_reload', 'pushstate_err');
          return;
        }
      }

      const maxChecks = crossFolder ? 28 : 16;
      let checks = 0;
      function waitFastSwitch() {
        pollTimer = null;
        const curConv = extractConvIdFromPath(location.pathname);
        const curFolder = extractFolderFromPath(location.pathname);
        const curSig = currentReadingPaneSig();
        const rendered = !!isMessageRenderedInReadingPane();

        // Cross-folder OWA quirk: first pushState switches into the new folder and strips
        // /id/<convId> down to /mail/<folder>; once in the new folder, push targetPath again!
        if (crossFolder && !repushedCross && !rendered &&
            curFolder.toLowerCase() === targetFolder.toLowerCase() &&
            curConv !== targetConvId && checks >= 4) {
          repushedCross = true;
          const r2 = findRowByConvId(targetConvId);
          if (r2) {
            r2.click();
          } else {
            try {
              window.history.pushState(null, '', targetPath);
              window.dispatchEvent(new PopStateEvent('popstate'));
            } catch (_) {}
          }
        }

        const switched = rendered && (curSig !== prevSig || (targetConvId && curConv === targetConvId && checks >= 3));

        if (switched) {
          const iframe = findCopilotIframe();
          const ir = iframe ? iframe.getBoundingClientRect() : null;
          if (iframe && ir && ir.width >= 100 && ir.height >= 100) {
            // Brief settle for OWA -> Copilot postMessage context push
            pollTimer = setTimeout(function () {
              pollTimer = null;
              if (!peekMode) promoteIframe(iframe);
              post('ready', 'fast=' + method + ' repushed=' + repushedCross + ' ms=' + (Date.now() - t0));
            }, 300);
            return;
          }
          // Reading pane switched, just need to open Copilot panel
          attempts = 0;
          msgReadySince = Date.now();
          clickedButtonAt = 0;
          pollTimer = setTimeout(tick, 150);
          return;
        }

        if (checks < maxChecks) {
          checks++;
          pollTimer = setTimeout(waitFastSwitch, 140);
        } else {
          // Tier 3: Safe fallback to full page reload
          post('fallback_reload', 'fast_timeout_' + method + '_ms=' + (Date.now() - t0));
        }
      }

      pollTimer = setTimeout(waitFastSwitch, 140);
    },
  };
})();
