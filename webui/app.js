(() => {
  "use strict";

  const csrfToken = document.querySelector('meta[name="asio-token"]')?.content || "";

  const app = {
    lang: "zh-CN",
    view: "overview",
    state: null,
    drivers: [],
    draftConfig: null,
    configDirty: false,
    volumeDragging: false,
    lastNonZeroVolume: 50,
    volTimer: null,
    sse: null,
    feedLogs: [],
    lastPlayCount: 0,
    lastPlayTick: 0,
    playRateHistory: Array(28).fill(0),
    selectedLogFile: null,
    loadedLogLines: [],
    logFilter: "all",
    logSearch: "",
    modalResolve: null
  };

  const $ = (id) => document.getElementById(id);

  function t(key) {
    const dict = (window.ASIO_I18N && window.ASIO_I18N[app.lang]) || (window.ASIO_I18N && window.ASIO_I18N.en) || {};
    const fallback = (window.ASIO_I18N && window.ASIO_I18N.en) || {};
    return dict[key] ?? fallback[key] ?? key;
  }

  function applyTranslations() {
    document.documentElement.lang = app.lang;
    document.querySelectorAll("[data-i18n]").forEach((el) => {
      const key = el.getAttribute("data-i18n");
      if (key) el.textContent = t(key);
    });
    document.querySelectorAll("[data-i18n-placeholder]").forEach((el) => {
      const key = el.getAttribute("data-i18n-placeholder");
      if (key) el.setAttribute("placeholder", t(key));
    });
    updatePageTitle();
    if (app.state) renderState(app.state);
    renderDrivers();
  }

  function updatePageTitle() {
    const titleKey = `nav.${app.view}`;
    $("page-title").textContent = t(titleKey);
  }

  async function api(method, url, body) {
    const headers = { "Accept": "application/json" };
    if (method !== "GET") {
      headers["X-Asio-Token"] = csrfToken;
      if (body !== undefined) headers["Content-Type"] = "application/json";
    }
    const resp = await fetch(url, {
      method,
      headers,
      body: body !== undefined ? JSON.stringify(body) : undefined
    });
    const text = await resp.text();
    let data = {};
    try { data = text ? JSON.parse(text) : {}; } catch { data = { ok: false, error: text }; }
    if (!resp.ok) {
      const err = new Error(data.error || `HTTP ${resp.status}`);
      err.status = resp.status;
      err.code = data.code || "";
      throw err;
    }
    return data;
  }

  function toast(message, kind = "ok", duration = 3600) {
    const stack = $("toast-stack");
    const el = document.createElement("div");
    el.className = `toast ${kind}`;
    el.textContent = message;
    stack.appendChild(el);
    setTimeout(() => {
      el.style.opacity = "0";
      el.style.transition = "opacity 180ms ease";
      setTimeout(() => el.remove(), 200);
    }, duration);
  }

  function confirmModal(title, desc) {
    return new Promise((resolve) => {
      $("modal-title").textContent = title;
      $("modal-desc").textContent = desc;
      $("modal-backdrop").classList.remove("hidden");
      app.modalResolve = resolve;
      $("modal-confirm").focus();
    });
  }

  function closeModal(result) {
    $("modal-backdrop").classList.add("hidden");
    if (app.modalResolve) {
      const fn = app.modalResolve;
      app.modalResolve = null;
      fn(result);
    }
  }

  function setSliderTrack(slider, val) {
    if (!slider) return;
    slider.value = String(val);
    slider.style.setProperty("--pct", `${Math.max(0, Math.min(100, val))}%`);
  }

  function escapeHtml(s) {
    return String(s)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function formatBytes(b) {
    if (b < 1024) return `${b} B`;
    if (b < 1024 * 1024) return `${(b / 1024).toFixed(1)} KB`;
    return `${(b / (1024 * 1024)).toFixed(2)} MB`;
  }

  function formatTime(unixMs) {
    if (!unixMs) return "";
    const d = new Date(unixMs);
    const pad = (n) => String(n).padStart(2, "0");
    return `${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
  }

  // ---- Navigation ----

  function switchView(view) {
    if (!document.getElementById(`view-${view}`)) return;
    app.view = view;
    document.querySelectorAll(".nav-item").forEach((btn) => {
      const active = btn.dataset.view === view;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", active ? "true" : "false");
    });
    document.querySelectorAll(".view").forEach((panel) => {
      panel.classList.toggle("active", panel.id === `view-${view}`);
    });
    updatePageTitle();
    if (view === "audio" || view === "test") refreshDrivers(false);
    if (view === "contract") refreshContract();
    if (view === "logs") refreshLogs();
    if (view === "overview") scanProcesses();
  }

  // ---- Volume Live Control ----

  function updateVolumeUI(vol) {
    const clamped = Math.max(0, Math.min(100, Math.round(Number(vol) || 0)));
    if (clamped > 0) app.lastNonZeroVolume = clamped;

    setSliderTrack($("quick-vol-slider"), clamped);
    setSliderTrack($("deck-vol-slider"), clamped);
    $("quick-vol-val").textContent = `${clamped}%`;
    $("deck-vol-val").innerHTML = `${clamped}<span class="vol-unit">%</span>`;
    $("deck-mute-label").textContent = clamped === 0 ? t("volume.unmute") : t("volume.mute");

    // Highlight matching preset chip
    $("vol-presets").querySelectorAll(".chip").forEach((c) => {
      c.classList.toggle("active", Number(c.dataset.vol) === clamped);
    });

    // Update mute icon in header
    const icon = $("quick-vol-icon");
    if (clamped === 0) {
      icon.innerHTML = '<polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"/><line x1="23" y1="9" x2="17" y2="15"/><line x1="17" y1="9" x2="23" y2="15"/>';
    } else if (clamped < 50) {
      icon.innerHTML = '<polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"/><path d="M15.54 8.46a5 5 0 0 1 0 7.07"/>';
    } else {
      icon.innerHTML = '<polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"/><path d="M15.54 8.46a5 5 0 0 1 0 7.07"/><path d="M19.07 4.93a10 10 0 0 1 0 14.14"/>';
    }

    // Also reflect in config form if user isn't editing a dirty form
    if (!app.configDirty && app.draftConfig) {
      app.draftConfig.volume = clamped;
      $("cfg-volume").value = clamped;
      setSliderTrack($("cfg-volume-range"), clamped);
      updateIniPreview();
    }
  }

  function scheduleVolumeSave(vol) {
    updateVolumeUI(vol);
    $("vol-sync-badge").textContent = t("volume.saving");
    clearTimeout(app.volTimer);
    app.volTimer = setTimeout(async () => {
      try {
        await api("POST", "/api/volume", { volume: vol });
        $("vol-sync-badge").textContent = t("volume.synced");
        setTimeout(() => {
          if ($("vol-sync-badge").textContent === t("volume.synced")) {
            $("vol-sync-badge").textContent = "";
          }
        }, 1600);
      } catch (err) {
        $("vol-sync-badge").textContent = "";
        toast(err.message, "err");
      }
    }, 110);
  }

  function toggleMute() {
    const cur = Number($("deck-vol-slider").value) || 0;
    const next = cur === 0 ? (app.lastNonZeroVolume || 50) : 0;
    scheduleVolumeSave(next);
  }

  // ---- Sparkline ----

  function pushPlayRate(playTotal) {
    const now = performance.now();
    if (app.lastPlayTick > 0 && playTotal >= app.lastPlayCount) {
      const dt = Math.max(0.2, (now - app.lastPlayTick) / 1000);
      const rate = (playTotal - app.lastPlayCount) / dt;
      app.playRateHistory.push(rate);
      if (app.playRateHistory.length > 28) app.playRateHistory.shift();
      $("kpi-rate-badge").textContent = `${rate.toFixed(1)}/s`;
    } else if (playTotal < app.lastPlayCount) {
      app.playRateHistory = Array(28).fill(0);
      $("kpi-rate-badge").textContent = "0/s";
    }
    app.lastPlayCount = playTotal;
    app.lastPlayTick = now;

    const vals = app.playRateHistory;
    const maxV = Math.max(4, ...vals);
    const w = 180, h = 34, pad = 3;
    const pts = vals.map((v, i) => {
      const x = (i / (vals.length - 1)) * w;
      const y = h - pad - ((v / maxV) * (h - pad * 2));
      return [x.toFixed(1), y.toFixed(1)];
    });
    const lineD = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p[0]},${p[1]}`).join(" ");
    const areaD = `${lineD} L${w},${h} L0,${h} Z`;
    $("spark-line").setAttribute("d", lineD);
    $("spark-area").setAttribute("d", areaD);
  }

  // ---- Render Global State ----

  function renderState(s) {
    app.state = s;
    $("app-version").textContent = `v${s.version || "1.2.1"}`;
    $("diag-root-path").textContent = s.rootDir || "—";

    const cfg = s.config || {};
    const w = s.watcher || {};
    const tel = s.telemetry || {};

    // Global Alerts
    $("alert-first-run").classList.toggle("hidden", !!cfg.configuredMarker || !cfg.valid);
    $("alert-config-invalid").classList.toggle("hidden", !!cfg.valid || !cfg.present);
    if (!cfg.valid && cfg.present) {
      $("alert-config-invalid-msg").textContent = cfg.error || "Invalid config.ini";
    }
    $("alert-external-watcher").classList.toggle("hidden", !w.externalWatcherRunning);

    $("nav-dot-audio").classList.toggle("hidden", !!cfg.configuredMarker && !!cfg.valid);

    // Volume Sync (don't fight while user is dragging)
    if (!app.volumeDragging) {
      updateVolumeUI(cfg.volume ?? 50);
    }

    // Config Form Sync when not dirty
    if (!app.configDirty) {
      app.draftConfig = {
        buffer: cfg.buffer ?? 16,
        driver: cfg.driver ?? 0,
        rate: cfg.rate ?? 48000,
        volume: cfg.volume ?? 50,
        debug: cfg.debug ?? 0,
        contractMode: cfg.contractMode ?? 1
      };
      syncConfigFormFromDraft();
    }

    // Configured badge
    const cfgBadge = $("cfg-configured-badge");
    cfgBadge.textContent = cfg.configuredMarker ? t("badge.configured") : t("badge.unconfigured");
    cfgBadge.className = `badge ${cfg.configuredMarker ? "emerald" : "amber"}`;

    // Diagnostic switches
    $("diag-debug-switch").checked = (cfg.debug || 0) === 1;
    $("diag-trace-switch").checked = !!cfg.playbackTraceEnabled;

    // Watcher State Machine
    const st = w.state || "idle";
    const isActiveWatch = st === "watching" || st === "attaching" || st === "ready";
    const isAttached = (w.attachedPid || 0) > 0;

    $("sidebar-status-dot").className = `pulse-dot ${st}`;
    $("sidebar-status-text").textContent = t(`state.${st}`);
    $("sidebar-status-sub").textContent = isAttached ? `PID ${w.attachedPid}` : `${w.targetProcess || "osu!"}.exe`;

    $("nav-dot-overview").className = `nav-dot ${st}`;
    $("hero-pulse").className = `pulse-ring ${st}`;
    $("hero-state-title").textContent = t(`state.${st}`);
    $("hero-state-desc").textContent = w.lastError && st !== "ready" ? w.lastError : t(`overview.${st}Desc`);

    const toggleBtn = $("btn-watcher-toggle");
    toggleBtn.className = isActiveWatch ? "btn btn-outline btn-lg" : "btn btn-primary btn-lg";
    $("btn-watcher-label").textContent = isActiveWatch ? t("overview.stopWatch") : t("overview.startWatch");
    $("btn-watcher-icon").innerHTML = isActiveWatch
      ? '<rect x="6" y="6" width="12" height="12" rx="2"/>'
      : '<polygon points="6 3 20 12 6 21 6 3"/>';

    // Target process input sync (only if unfocused)
    if (document.activeElement !== $("target-process-input") && w.targetProcess) {
      $("target-process-input").value = w.targetProcess;
    }

    // Contract badge on hero & sidebar
    const verdict = w.contractVerdict || "";
    const heroBadge = $("hero-contract-badge");
    const navBadge = $("nav-badge-contract");
    if (verdict === "verified") {
      heroBadge.textContent = "[Verified Contract]";
      heroBadge.className = "badge emerald mono";
      navBadge.textContent = "T3";
      navBadge.className = "nav-badge badge emerald";
    } else if (verdict === "adaptive") {
      heroBadge.textContent = "[Compat/Adaptive]";
      heroBadge.className = "badge amber mono";
      navBadge.textContent = "T2";
      navBadge.className = "nav-badge badge amber";
    } else if (verdict === "failed") {
      heroBadge.textContent = "[Contract Failed]";
      heroBadge.className = "badge rose mono";
      navBadge.textContent = "ERR";
      navBadge.className = "nav-badge badge rose";
    } else {
      heroBadge.className = "badge hidden";
      navBadge.className = "nav-badge hidden";
    }

    // Session Strip
    const showStrip = isAttached || !!w.deviceInfoLine;
    $("session-strip").classList.toggle("hidden", !showStrip);
    if (showStrip) {
      $("sess-pid").textContent = isAttached ? String(w.attachedPid) : "—";
      const sessionMode = tel.liveContractMode === 0 ? "Strict (0)" : tel.liveContractMode === 1 ? "Adaptive (1)" : (cfg.contractMode === 0 ? "Strict (0)" : "Adaptive (1)");
      $("sess-mode").textContent = sessionMode;
      $("sess-device").textContent = w.deviceInfoLine || "—";
      $("sess-buf-wrap").classList.toggle("hidden", !w.bufferDurationLine);
      $("sess-buffer").textContent = w.bufferDurationLine || "—";
    }

    // Hardware probe disable state when attached
    const verifyBtn = $("btn-cfg-verify-save");
    verifyBtn.disabled = isAttached;
    verifyBtn.title = isAttached ? t("audio.busyHint") : "";

    ["btn-test-left", "btn-test-right", "btn-test-both"].forEach((id) => {
      $(id).disabled = isAttached || app.drivers.length === 0;
    });

    // Telemetry KPIs
    const stats = tel.stats || {};
    $("kpi-play").textContent = String(stats.playRequests || 0);
    $("kpi-started").textContent = String(stats.starts || 0);
    $("kpi-finished").textContent = String(stats.finished || 0);
    $("kpi-stale").textContent = String(stats.staleRejected || 0);
    pushPlayRate(stats.playRequests || 0);

    $("kpi-samples").textContent = String(stats.samplesLoaded || 0);
    $("kpi-missing").textContent = String(stats.missingSamples || 0);
    $("kpi-missing").className = (stats.missingSamples || 0) > 0 ? "mono danger-text" : "mono";
    const qDepth = tel.queueDepth || 0;
    const qCap = tel.queueCapacity || 8192;
    $("kpi-queue").textContent = String(qDepth);
    $("kpi-queue-pct").textContent = `${qDepth} / ${qCap}`;
    $("kpi-queue-bar").style.width = `${Math.min(100, (qDepth / qCap) * 100).toFixed(1)}%`;

    const leaseBadge = $("kpi-lease-badge");
    if (!tel.poolMappingAvailable) {
      leaseBadge.textContent = t("tele.inactive");
      leaseBadge.className = "badge";
      $("kpi-recovery-state").textContent = "—";
      $("kpi-recovery-cause").textContent = "—";
    } else {
      const fresh = tel.backendReady && tel.heartbeatFresh && tel.hookHeartbeatFresh;
      leaseBadge.textContent = fresh ? t("tele.fresh") : t("tele.staleLease");
      leaseBadge.className = `badge ${fresh ? "emerald" : "amber"}`;
      $("kpi-recovery-state").textContent = (tel.recoveryStateName || "running").toUpperCase();
      $("kpi-recovery-cause").textContent = tel.recoveries > 0
        ? `cause=${tel.recoverySource} stale=${tel.recoveryStale} age=${tel.recoveryAgeMs}ms`
        : `backend=${tel.backendReady ? 1 : 0} hook=${tel.hookAttached ? 1 : 0}`;
    }
    $("kpi-epoch").textContent = String(tel.epoch || 0);
    $("kpi-recoveries").textContent = String(tel.recoveries || 0);

    const diagBadge = $("kpi-diag-badge");
    const diagActive = !!tel.diagnosticsEnabled || (cfg.debug === 1);
    diagBadge.textContent = diagActive ? t("tele.diagOn") : t("tele.diagOff");
    diagBadge.className = `badge ${diagActive ? "sky" : ""}`;

    const ql = tel.queueLatency || {};
    $("kpi-qlat").textContent = ql.count > 0
      ? `p50 ${Number(ql.p50).toFixed(3)} · p95 ${Number(ql.p95).toFixed(3)} ms`
      : "p50 — · p95 —";
    $("kpi-lock-wait").textContent = `${tel.stateLockWaitMaxUs || 0} µs`;
    $("kpi-lock-hold").textContent = `${tel.stateLockHoldMaxUs || 0} µs`;
    $("kpi-native-max").textContent = `Native max: ${tel.nativeCallMaxUs || 0} µs (${tel.nativeCallMaxName || "none"})`;

    // Integrity Grid
    renderIntegrity(s.integrity || {});

    // Recent logs bootstrap
    if (Array.isArray(s.recentLogs) && s.recentLogs.length && app.feedLogs.length === 0) {
      app.feedLogs = s.recentLogs.slice(-150);
      renderOverviewFeed();
    }
  }

  function renderIntegrity(integ) {
    const items = [
      ["asio_backend.exe", integ.backendExe],
      ["osu!asio_sound.dll", integ.hookDll],
      ["fmod.dll", integ.fmodDll],
      ["Asio.ManagedBridge.dll", integ.managedBridge],
      ["config.exe", integ.configExe],
      ["AsioDeviceCheck.exe", integ.deviceCheckExe],
      [`locales (${integ.localesCount || 0}/5)`, (integ.localesCount || 0) >= 5]
    ];
    $("integrity-grid").innerHTML = items.map(([label, ok]) => `
      <div class="integ-item">
        <span class="truncate">${escapeHtml(label)}</span>
        <span class="badge ${ok ? "emerald" : "rose"}">${ok ? "OK" : "MISS"}</span>
      </div>
    `).join("");
  }

  function classifyTermLine(stream, text) {
    if (stream === "stderr" || /\[Contract Failed\]|failed|error|fault/i.test(text)) return "err";
    if (/\[ASIO_READY\]|\[Verified Contract\]/.test(text)) return "ready";
    if (/\[Compat\/Adaptive\]|recovery|stale/i.test(text)) return "adaptive";
    if (stream === "watcher") return "watcher";
    if (/\[FMOD\]|\[ASIO config\]/.test(text)) return "info";
    return "muted";
  }

  function renderOverviewFeed() {
    const box = $("overview-feed");
    if (!app.feedLogs.length) {
      box.innerHTML = `<div class="term-empty">${escapeHtml(t("overview.feedEmpty"))}</div>`;
      return;
    }
    const atBottom = box.scrollHeight - box.scrollTop - box.clientHeight < 40;
    box.innerHTML = app.feedLogs.slice(-80).map((entry) => {
      const cls = classifyTermLine(entry.stream, entry.text);
      return `<div class="term-line ${cls}">${escapeHtml(entry.text)}</div>`;
    }).join("");
    if (atBottom) box.scrollTop = box.scrollHeight;
  }

  // ---- Processes ----

  async function scanProcesses() {
    const name = $("target-process-input").value.trim() || "osu!";
    try {
      const res = await api("GET", `/api/processes?name=${encodeURIComponent(name)}`);
      const list = res.processes || [];
      $("proc-count").textContent = String(list.length);
      const box = $("process-list");
      if (!list.length) {
        box.innerHTML = `<div class="empty-inline">${escapeHtml(t("overview.noMatchingProc"))}</div>`;
        return;
      }
      const attachedPid = app.state?.watcher?.attachedPid || 0;
      box.innerHTML = list.map((p) => {
        const isCurrent = attachedPid === p.pid;
        const badge = p.validClient
          ? `<span class="badge emerald">${escapeHtml(t("common.valid"))}</span>`
          : `<span class="badge rose" title="${escapeHtml(p.missingFiles || "")}">${escapeHtml(t("common.invalid"))}</span>`;
        const btn = isCurrent
          ? `<span class="badge accent">${escapeHtml(t("common.attached"))}</span>`
          : (p.validClient
              ? `<button class="btn btn-outline btn-sm" type="button" data-attach-pid="${p.pid}">${escapeHtml(t("common.attach"))}</button>`
              : "");
        return `
          <div class="proc-row">
            <div class="proc-info">
              <div class="proc-top">
                <span class="mono">${escapeHtml(p.exeName)}</span>
                <span class="mono muted-text">PID ${p.pid}</span>
                ${badge}
              </div>
              <div class="proc-path mono">${escapeHtml(p.fullPath || "—")}</div>
            </div>
            ${btn}
          </div>
        `;
      }).join("");
    } catch (err) {
      toast(err.message, "err");
    }
  }

  // ---- ASIO Drivers & Config Form ----

  async function refreshDrivers(showToast = false) {
    try {
      const res = await api("GET", "/api/devices");
      app.drivers = res.drivers || [];
      renderDrivers();
      if (showToast) toast(`${app.drivers.length} ASIO driver(s) enumerated`, "ok");
    } catch (err) {
      $("driver-grid").innerHTML = `<div class="empty-state danger-text">${escapeHtml(err.message)}</div>`;
    }
  }

  function renderDrivers() {
    const grid = $("driver-grid");
    const sel = $("test-driver-select");
    const selectedId = app.draftConfig ? app.draftConfig.driver : (app.state?.config?.driver ?? 0);

    if (!app.drivers.length) {
      grid.innerHTML = `<div class="empty-state">${escapeHtml(t("audio.noDrivers"))}</div>`;
      sel.innerHTML = `<option value="0">${escapeHtml(t("audio.noDrivers"))}</option>`;
      return;
    }

    grid.innerHTML = app.drivers.map((d) => {
      const active = d.id === selectedId;
      return `
        <button type="button" class="driver-card ${active ? "selected" : ""}" data-driver-id="${d.id}">
          <div class="driver-top">
            <span class="badge ${active ? "accent" : ""} mono">DeviceID ${d.id}</span>
            <span class="badge subtle mono">Stereo L/R</span>
          </div>
          <div class="driver-name">${escapeHtml(d.name)}</div>
          <div class="driver-meta mono">
            <span>${d.defaultRate} Hz</span>
            <span>·</span>
            <span>${d.channels} ch</span>
          </div>
        </button>
      `;
    }).join("");

    const prevTestVal = sel.value;
    sel.innerHTML = app.drivers.map((d) =>
      `<option value="${d.id}">DeviceID ${d.id}: ${escapeHtml(d.name)} (${d.defaultRate} Hz, ${d.channels} ch)</option>`
    ).join("");
    if (prevTestVal && app.drivers.some((d) => String(d.id) === prevTestVal)) {
      sel.value = prevTestVal;
    } else if (app.drivers.some((d) => d.id === selectedId)) {
      sel.value = String(selectedId);
    }

    const isAttached = (app.state?.watcher?.attachedPid || 0) > 0;
    ["btn-test-left", "btn-test-right", "btn-test-both"].forEach((id) => {
      $(id).disabled = isAttached || app.drivers.length === 0;
    });
  }

  function syncConfigFormFromDraft() {
    if (!app.draftConfig) return;
    const d = app.draftConfig;
    $("cfg-buffer").value = d.buffer;
    $("cfg-rate").value = d.rate;
    $("cfg-volume").value = d.volume;
    setSliderTrack($("cfg-volume-range"), d.volume);
    $("cfg-debug").checked = d.debug === 1;

    document.querySelectorAll('input[name="cfg-contract"]').forEach((r) => {
      r.checked = Number(r.value) === d.contractMode;
    });
    $("rc-adaptive").classList.toggle("selected", d.contractMode === 1);
    $("rc-strict").classList.toggle("selected", d.contractMode === 0);

    // Highlight matching buffer/rate chips
    document.querySelectorAll('[data-target="cfg-buffer"] .chip').forEach((c) => {
      c.classList.toggle("active", Number(c.dataset.val) === Number(d.buffer));
    });
    document.querySelectorAll('[data-target="cfg-rate"] .chip').forEach((c) => {
      c.classList.toggle("active", Number(c.dataset.val) === Number(d.rate));
    });

    updateBufferDurationReadout();
    updateConfigDiffBadges();
    updateIniPreview();
    renderDrivers();
  }

  function updateBufferDurationReadout() {
    const buf = Math.max(1, Number($("cfg-buffer").value) || 16);
    let rate = Number($("cfg-rate").value) || 0;
    if (rate === 0) {
      const drv = app.drivers.find((x) => x.id === (app.draftConfig?.driver ?? 0));
      rate = drv && drv.defaultRate >= 8000 ? drv.defaultRate : 48000;
    }
    const ms = (buf * 2 * 1000) / Math.max(8000, rate);
    $("cfg-buffer-ms").textContent = `${ms.toFixed(4)} ms`;
  }

  function updateConfigDiffBadges() {
    const cur = app.state?.config;
    const d = app.draftConfig;
    if (!cur || !d) return;
    const liveDiff = d.volume !== cur.volume || d.debug !== cur.debug;
    const restartDiff = d.driver !== cur.driver || d.buffer !== cur.buffer || d.rate !== cur.rate || d.contractMode !== cur.contractMode;
    const bLive = $("cfg-diff-live");
    const bRest = $("cfg-diff-restart");
    bLive.classList.toggle("hidden", !liveDiff);
    bLive.textContent = t("audio.diffLive");
    bLive.className = liveDiff ? "badge emerald" : "badge hidden";
    bRest.classList.toggle("hidden", !restartDiff);
    bRest.textContent = t("audio.diffRestart");
  }

  function updateIniPreview() {
    if (!app.draftConfig) return;
    const d = app.draftConfig;
    $("cfg-ini-preview").textContent =
      `[Config]\nBuffer Size = ${d.buffer}\nASIO Driver ID = ${d.driver}\nSample Rate = ${d.rate}\nOutput Volume = ${d.volume}\nDebug Log = ${d.debug}\nContract Mode = ${d.contractMode}`;
  }

  async function saveConfig(verifyDevice) {
    if (!app.draftConfig) return;
    const payload = { ...app.draftConfig, verifyDevice, markConfigured: verifyDevice };
    const btn = verifyDevice ? $("btn-cfg-verify-save") : $("btn-cfg-save-direct");
    btn.disabled = true;
    try {
      const res = await api("POST", "/api/config", payload);
      app.configDirty = false;
      toast(verifyDevice ? t("toast.configVerified") : t("toast.configSaved"), "ok");
      if (res.restartRequired && (app.state?.watcher?.attachedPid || 0) > 0) {
        toast(t("audio.diffRestart"), "warn", 4500);
      }
      const next = await api("GET", "/api/state");
      renderState(next);
    } catch (err) {
      toast(err.message, "err", 5200);
    } finally {
      btn.disabled = verifyDevice && (app.state?.watcher?.attachedPid || 0) > 0;
    }
  }

  // ---- Device Test ----

  async function runStereoTest(side) {
    const driverId = Number($("test-driver-select").value) || 0;
    const spkL = $("spk-left");
    const spkR = $("spk-right");
    const resultBox = $("stereo-test-result");
    const btns = ["btn-test-left", "btn-test-right", "btn-test-both"];
    btns.forEach((id) => ($(id).disabled = true));

    spkL.classList.toggle("active", side === "left" || side === "both");
    spkR.classList.toggle("active", side === "right");
    let switchTimer = null;
    if (side === "both") {
      switchTimer = setTimeout(() => {
        spkL.classList.remove("active");
        spkR.classList.add("active");
      }, 450);
    }

    try {
      const cfg = app.state?.config || {};
      const res = await api("POST", "/api/device/test-stereo", {
        driverId,
        side,
        bufferSize: cfg.buffer || 16,
        sampleRate: cfg.rate || 48000
      });
      resultBox.className = "test-result ok";
      resultBox.textContent = `${res.driverName} (${res.actualRate} Hz) — ${t("test.doneNote")}`;

      const chWrap = $("physical-channels-wrap");
      const chBody = $("physical-channels-body");
      if (Array.isArray(res.channels) && res.channels.length) {
        chWrap.classList.remove("hidden");
        chBody.innerHTML = res.channels.map((c) => `
          <tr>
            <td>${c.index}</td>
            <td>${escapeHtml(c.name)}</td>
            <td>${c.speaker}</td>
          </tr>
        `).join("");
      }
    } catch (err) {
      resultBox.className = "test-result err";
      resultBox.textContent = err.message;
      toast(err.message, "err");
    } finally {
      clearTimeout(switchTimer);
      spkL.classList.remove("active");
      spkR.classList.remove("active");
      const isAttached = (app.state?.watcher?.attachedPid || 0) > 0;
      btns.forEach((id) => ($(id).disabled = isAttached || app.drivers.length === 0));
    }
  }

  async function runSelfTest() {
    const btn = $("btn-run-selftest");
    btn.disabled = true;
    try {
      const res = await api("POST", "/api/device/self-test", {});
      $("st-pcm").textContent = res.pcmOk ? "PASS (16800 frames · 0.35s)" : "FAIL";
      $("st-pcm").className = `mono ${res.pcmOk ? "badge emerald" : "badge rose"}`;
      $("st-peak").textContent = Number(res.peak || 0).toFixed(6);
      $("st-fmod").textContent = res.silentFmodResult || "OK";
      $("st-fmod").className = `mono ${res.ok ? "badge emerald" : "badge rose"}`;
      toast("FMOD NOSOUND self-test passed", "ok");
    } catch (err) {
      toast(err.message, "err");
    } finally {
      btn.disabled = false;
    }
  }

  // ---- Audio Contract ----

  async function refreshContract() {
    try {
      const res = await api("GET", "/api/contract");
      $("ct-tier1-count").textContent = `${res.tier1RuleCount || 81} rules`;
      $("ct-tier2-count").textContent = `${res.tier2AnchorCount || 41} anchors · Rev ${res.projectionRevision || 2}`;
      const pairs = res.reviewedContracts || [];
      $("ct-tier3-count").textContent = `${pairs.length} reviewed pairs`;

      $("contract-reviewed-body").innerHTML = pairs.map((p) => `
        <tr>
          <td>${escapeHtml(p.id || "—")}</td>
          <td>${escapeHtml(p.gameVersion || "—")}</td>
          <td>${escapeHtml(p.frameworkVersion || "—")}</td>
        </tr>
      `).join("");

      const latest = res.latestManagedLog || {};
      $("ct-latest-file").textContent = latest.file || "—";
      const vBadge = $("ct-latest-verdict");
      if (latest.verdict === "verified") {
        vBadge.textContent = "[Verified Contract]";
        vBadge.className = "badge emerald mono";
      } else if (latest.verdict === "adaptive") {
        vBadge.textContent = "[Compat/Adaptive]";
        vBadge.className = "badge amber mono";
      } else if (latest.verdict === "failed") {
        vBadge.textContent = "[Contract Failed]";
        vBadge.className = "badge rose mono";
      } else {
        vBadge.textContent = "—";
        vBadge.className = "badge";
      }

      const details = $("ct-latest-details");
      const allLines = [
        ...(latest.summaryLines || []).map((x) => ({ cls: latest.verdict === "verified" ? "ok" : latest.verdict === "adaptive" ? "warn" : "err", text: x })),
        ...(latest.tier1 || []).map((x) => ({ cls: "err", text: x })),
        ...(latest.tier2 || []).map((x) => ({ cls: "err", text: x })),
        ...(latest.tier3 || []).map((x) => ({ cls: "warn", text: x }))
      ];
      if (!allLines.length) {
        details.innerHTML = `<div class="empty-inline">${escapeHtml(t("contract.noManagedLog"))}</div>`;
      } else {
        details.innerHTML = allLines.map((l) => `<div class="ct-line ${l.cls}">${escapeHtml(l.text)}</div>`).join("");
      }
    } catch (err) {
      toast(err.message, "err");
    }
  }

  // ---- Log Inspector ----

  async function refreshLogs() {
    try {
      const res = await api("GET", "/api/logs");
      const files = res.files || [];
      const listEl = $("log-file-list");
      if (!files.length) {
        listEl.innerHTML = `<div class="empty-inline">${escapeHtml(t("diag.noLogs"))}</div>`;
        app.selectedLogFile = null;
        app.loadedLogLines = [];
        renderLogContent();
        return;
      }
      if (!app.selectedLogFile || !files.some((f) => f.name === app.selectedLogFile)) {
        app.selectedLogFile = files[0].name;
      }
      listEl.innerHTML = files.map((f) => `
        <button type="button" class="log-file-btn ${f.name === app.selectedLogFile ? "active" : ""}" data-log-file="${escapeHtml(f.name)}">
          <div class="log-file-name mono">${escapeHtml(f.name)}</div>
          <div class="log-file-meta mono">
            <span>${escapeHtml(f.category)} · ${formatBytes(f.bytes)}</span>
            <span>${formatTime(f.modifiedMs)}</span>
          </div>
        </button>
      `).join("");
      await loadLogFile(app.selectedLogFile);
    } catch (err) {
      toast(err.message, "err");
    }
  }

  async function loadLogFile(name) {
    if (!name) return;
    app.selectedLogFile = name;
    document.querySelectorAll(".log-file-btn").forEach((b) => {
      b.classList.toggle("active", b.dataset.logFile === name);
    });
    try {
      const res = await api("GET", `/api/logs/read?file=${encodeURIComponent(name)}&tail=1500`);
      app.loadedLogLines = res.lines || [];
      renderLogContent();
    } catch (err) {
      $("log-content").innerHTML = `<div class="term-line err">${escapeHtml(err.message)}</div>`;
    }
  }

  function renderLogContent() {
    const box = $("log-content");
    if (!app.selectedLogFile) {
      box.innerHTML = `<div class="term-empty">${escapeHtml(t("diag.selectLog"))}</div>`;
      return;
    }
    const q = app.logSearch.toLowerCase();
    const filtered = app.loadedLogLines.filter((line) => {
      if (q && !line.toLowerCase().includes(q)) return false;
      if (app.logFilter === "contract") return /contract|verified|adaptive|tier[123]/i.test(line);
      if (app.logFilter === "status") return /\[ASIO status\]|\[ASIO_READY\]|\[ASIO config\]|\[FMOD\]/i.test(line);
      if (app.logFilter === "recovery") return /recovery|\[ASIO lock\]|lease|heartbeat/i.test(line);
      if (app.logFilter === "error") return /fail|error|fault|warn|reject|disabled/i.test(line);
      return true;
    });
    if (!filtered.length) {
      box.innerHTML = `<div class="term-empty">0 matching lines.</div>`;
      return;
    }
    box.innerHTML = filtered.map((line) => {
      const cls = classifyTermLine("stdout", line);
      return `<div class="term-line ${cls}">${escapeHtml(line)}</div>`;
    }).join("");
    box.scrollTop = box.scrollHeight;
  }

  // ---- SSE Stream ----

  function connectSSE() {
    if (app.sse) { try { app.sse.close(); } catch {} }
    const es = new EventSource("/api/events");
    app.sse = es;

    es.onopen = () => {
      $("sse-dot").classList.remove("offline");
      $("sse-label").textContent = t("state.live");
    };

    es.addEventListener("state", (ev) => {
      try {
        const data = JSON.parse(ev.data);
        renderState(data);
      } catch {}
    });

    es.addEventListener("logs", (ev) => {
      try {
        const lines = JSON.parse(ev.data);
        if (Array.isArray(lines) && lines.length) {
          app.feedLogs.push(...lines);
          if (app.feedLogs.length > 300) app.feedLogs = app.feedLogs.slice(-300);
          renderOverviewFeed();
        }
      } catch {}
    });

    es.onerror = () => {
      $("sse-dot").classList.add("offline");
      $("sse-label").textContent = t("state.reconnecting");
    };
  }

  // ---- Event Wiring ----

  function bindEvents() {
    // Navigation tabs & jump buttons
    document.querySelectorAll(".nav-item").forEach((btn) => {
      btn.addEventListener("click", () => switchView(btn.dataset.view));
    });
    document.querySelectorAll("[data-goto]").forEach((btn) => {
      btn.addEventListener("click", () => switchView(btn.dataset.goto));
    });

    // Theme toggle
    const savedTheme = localStorage.getItem("asio_webui_theme") || "dark";
    document.documentElement.setAttribute("data-theme", savedTheme);
    $("btn-theme").addEventListener("click", () => {
      const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
      document.documentElement.setAttribute("data-theme", next);
      localStorage.setItem("asio_webui_theme", next);
    });

    // Language selector
    $("language-select").addEventListener("change", async (e) => {
      const code = e.target.value;
      app.lang = code;
      applyTranslations();
      try {
        await api("POST", "/api/language", { code });
        toast(t("toast.langSaved"), "ok");
      } catch (err) {
        toast(err.message, "err");
      }
    });

    // Shutdown button
    $("btn-shutdown").addEventListener("click", async () => {
      const ok = await confirmModal(t("modal.shutdownTitle"), t("modal.shutdownDesc"));
      if (!ok) return;
      try {
        await api("POST", "/api/shutdown", {});
        toast(t("toast.shutdown"), "warn", 8000);
        if (app.sse) app.sse.close();
        setTimeout(() => window.close(), 600);
      } catch (err) {
        toast(err.message, "err");
      }
    });

    // Modal controls
    $("modal-cancel").addEventListener("click", () => closeModal(false));
    $("modal-confirm").addEventListener("click", () => closeModal(true));
    $("modal-backdrop").addEventListener("click", (e) => {
      if (e.target === $("modal-backdrop")) closeModal(false);
    });

    // Volume sliders (header + overview deck)
    [$("quick-vol-slider"), $("deck-vol-slider")].forEach((sl) => {
      sl.addEventListener("pointerdown", () => { app.volumeDragging = true; });
      sl.addEventListener("pointerup", () => { app.volumeDragging = false; });
      sl.addEventListener("input", (e) => scheduleVolumeSave(Number(e.target.value)));
    });
    $("quick-mute-btn").addEventListener("click", toggleMute);
    $("deck-mute-btn").addEventListener("click", toggleMute);
    $("vol-presets").addEventListener("click", (e) => {
      const btn = e.target.closest("[data-vol]");
      if (btn) scheduleVolumeSave(Number(btn.dataset.vol));
    });

    // Watcher toggle & process actions
    $("btn-watcher-toggle").addEventListener("click", async () => {
      const st = app.state?.watcher?.state || "idle";
      const active = st === "watching" || st === "attaching" || st === "ready";
      const btn = $("btn-watcher-toggle");
      btn.disabled = true;
      try {
        if (active) {
          await api("POST", "/api/watcher/stop", {});
          toast(t("toast.watchStopped"), "ok");
        } else {
          const processName = $("target-process-input").value.trim() || "osu!";
          const diagnostics = $("opt-diagnostics").checked;
          await api("POST", "/api/watcher/start", { processName, diagnostics });
          toast(t("toast.watchStarted"), "ok");
        }
        const s = await api("GET", "/api/state");
        renderState(s);
      } catch (err) {
        toast(err.message, "err");
      } finally {
        btn.disabled = false;
      }
    });

    $("btn-scan-procs").addEventListener("click", scanProcesses);
    $("process-list").addEventListener("click", async (e) => {
      const btn = e.target.closest("[data-attach-pid]");
      if (!btn) return;
      const targetPid = Number(btn.dataset.attachPid);
      const processName = $("target-process-input").value.trim() || "osu!";
      const diagnostics = $("opt-diagnostics").checked;
      try {
        await api("POST", "/api/watcher/start", { processName, diagnostics, targetPid });
        toast(t("toast.watchStarted"), "ok");
      } catch (err) {
        toast(err.message, "err");
      }
    });

    // Audio & ASIO config interactions
    $("btn-refresh-drivers").addEventListener("click", () => refreshDrivers(true));
    $("driver-grid").addEventListener("click", (e) => {
      const card = e.target.closest("[data-driver-id]");
      if (!card || !app.draftConfig) return;
      app.draftConfig.driver = Number(card.dataset.driverId);
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    $("cfg-buffer").addEventListener("input", (e) => {
      if (!app.draftConfig) return;
      app.draftConfig.buffer = parseInt(e.target.value, 10) || 16;
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    $("cfg-rate").addEventListener("input", (e) => {
      if (!app.draftConfig) return;
      app.draftConfig.rate = parseInt(e.target.value, 10) || 0;
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    document.querySelectorAll("[data-target]").forEach((row) => {
      row.addEventListener("click", (e) => {
        const chip = e.target.closest("[data-val]");
        if (!chip || !app.draftConfig) return;
        const val = Number(chip.dataset.val);
        if (row.dataset.target === "cfg-buffer") app.draftConfig.buffer = val;
        if (row.dataset.target === "cfg-rate") app.draftConfig.rate = val;
        app.configDirty = true;
        syncConfigFormFromDraft();
      });
    });

    $("cfg-volume-range").addEventListener("input", (e) => {
      if (!app.draftConfig) return;
      app.draftConfig.volume = Number(e.target.value);
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    $("cfg-volume").addEventListener("input", (e) => {
      if (!app.draftConfig) return;
      app.draftConfig.volume = Math.max(0, Math.min(100, parseInt(e.target.value, 10) || 0));
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    $("cfg-debug").addEventListener("change", (e) => {
      if (!app.draftConfig) return;
      app.draftConfig.debug = e.target.checked ? 1 : 0;
      app.configDirty = true;
      syncConfigFormFromDraft();
    });

    document.querySelectorAll('input[name="cfg-contract"]').forEach((r) => {
      r.addEventListener("change", (e) => {
        if (!app.draftConfig) return;
        app.draftConfig.contractMode = Number(e.target.value);
        app.configDirty = true;
        syncConfigFormFromDraft();
      });
    });

    $("btn-cfg-defaults").addEventListener("click", () => {
      app.draftConfig = { buffer: 16, driver: 0, rate: 48000, volume: 50, debug: 0, contractMode: 1 };
      app.configDirty = true;
      syncConfigFormFromDraft();
    });
    $("btn-cfg-save-direct").addEventListener("click", () => saveConfig(false));
    $("btn-cfg-verify-save").addEventListener("click", () => saveConfig(true));

    // Device Test buttons
    $("btn-test-left").addEventListener("click", () => runStereoTest("left"));
    $("btn-test-right").addEventListener("click", () => runStereoTest("right"));
    $("btn-test-both").addEventListener("click", () => runStereoTest("both"));
    $("btn-run-selftest").addEventListener("click", runSelfTest);

    // Contract refresh
    $("btn-refresh-contract").addEventListener("click", refreshContract);

    // Diagnostics & Logs
    $("diag-debug-switch").addEventListener("change", async (e) => {
      const cfg = app.state?.config;
      if (!cfg) return;
      try {
        await api("POST", "/api/config", {
          buffer: cfg.buffer, driver: cfg.driver, rate: cfg.rate,
          volume: cfg.volume, debug: e.target.checked ? 1 : 0, contractMode: cfg.contractMode,
          verifyDevice: false
        });
        toast(t("toast.configSaved"), "ok");
      } catch (err) {
        e.target.checked = !e.target.checked;
        toast(err.message, "err");
      }
    });

    $("diag-trace-switch").addEventListener("change", async (e) => {
      const enabled = e.target.checked;
      try {
        await api("POST", "/api/trace", { enabled });
        toast(enabled ? t("toast.traceOn") : t("toast.traceOff"), "ok");
      } catch (err) {
        e.target.checked = !enabled;
        toast(err.message, "err");
      }
    });

    $("btn-open-logs-dir").addEventListener("click", async () => {
      try { await api("POST", "/api/open-logs-folder", {}); } catch (err) { toast(err.message, "err"); }
    });
    $("btn-refresh-logs").addEventListener("click", refreshLogs);
    $("log-file-list").addEventListener("click", (e) => {
      const btn = e.target.closest("[data-log-file]");
      if (btn) loadLogFile(btn.dataset.logFile);
    });
    $("log-filter-chips").addEventListener("click", (e) => {
      const chip = e.target.closest("[data-filter]");
      if (!chip) return;
      app.logFilter = chip.dataset.filter;
      $("log-filter-chips").querySelectorAll(".chip").forEach((c) => c.classList.toggle("active", c === chip));
      renderLogContent();
    });
    $("log-search").addEventListener("input", (e) => {
      app.logSearch = e.target.value;
      renderLogContent();
    });
    $("btn-copy-log").addEventListener("click", async () => {
      if (!app.loadedLogLines.length) return;
      try {
        await navigator.clipboard.writeText(app.loadedLogLines.join("\n"));
        toast(t("toast.copied"), "ok");
      } catch {
        toast("Clipboard unavailable", "err");
      }
    });
    $("btn-download-log").addEventListener("click", () => {
      if (!app.selectedLogFile || !app.loadedLogLines.length) return;
      const blob = new Blob([app.loadedLogLines.join("\n")], { type: "text/plain;charset=utf-8" });
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = app.selectedLogFile;
      a.click();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    });
    $("btn-clear-logs").addEventListener("click", async () => {
      const ok = await confirmModal(t("modal.clearLogsTitle"), t("modal.clearLogsDesc"));
      if (!ok) return;
      try {
        await api("DELETE", "/api/logs");
        toast(t("toast.logsCleared"), "ok");
        await refreshLogs();
      } catch (err) {
        toast(err.message, "err");
      }
    });

    // Keyboard shortcuts (1-5 views, M mute, Esc modal)
    window.addEventListener("keydown", (e) => {
      if (e.key === "Escape" && !$("modal-backdrop").classList.contains("hidden")) {
        closeModal(false);
        return;
      }
      const tag = document.activeElement?.tagName;
      if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT") return;
      if (e.key === "1") switchView("overview");
      else if (e.key === "2") switchView("audio");
      else if (e.key === "3") switchView("test");
      else if (e.key === "4") switchView("contract");
      else if (e.key === "5") switchView("logs");
      else if (e.key.toLowerCase() === "m") toggleMute();
    });
  }

  async function init() {
    bindEvents();
    try {
      const s = await api("GET", "/api/state");
      // Pick saved language, or auto-detect browser language on first run
      if (s.hasSavedLanguage && s.language && window.ASIO_I18N[s.language]) {
        app.lang = s.language;
      } else {
        const navLang = (navigator.language || "en").toLowerCase();
        if (navLang.startsWith("zh-tw") || navLang.startsWith("zh-hk")) app.lang = "zh-TW";
        else if (navLang.startsWith("zh")) app.lang = "zh-CN";
        else if (navLang.startsWith("fr")) app.lang = "fr";
        else if (navLang.startsWith("es")) app.lang = "es";
        else app.lang = "en";
      }
      $("language-select").value = app.lang;
      applyTranslations();
      renderState(s);
      connectSSE();
      refreshDrivers(false);
      scanProcesses();
      setInterval(() => {
        if (app.view === "overview") scanProcesses();
      }, 4000);
    } catch (err) {
      toast(`Failed to connect to local ASIO client: ${err.message}`, "err", 8000);
    }
  }

  init();
})();
