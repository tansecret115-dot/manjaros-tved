/* ================================================================
   tved — site behaviour
   ================================================================ */
(() => {
  "use strict";

  const $ = (sel, root = document) => root.querySelector(sel);
  const $$ = (sel, root = document) => Array.from(root.querySelectorAll(sel));
  const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
  const fmtTime = (s, dec = 0) => {
    if (!Number.isFinite(s) || s < 0) s = 0;
    const m = Math.floor(s / 60);
    const sec = s - m * 60;
    return `${m}:${sec.toFixed(dec).padStart(dec ? dec + 3 : 2, "0")}`;
  };

  document.documentElement.classList.add("js");
  const year = $("#year");
  if (year) year.textContent = String(new Date().getFullYear());

  /* ---------------------------------------------------------------- header */
  const header = $("#site-header");
  const menuToggle = $(".menu-toggle");
  const mobileNav = $("#mobile-nav");
  const updateHeader = () => header?.classList.toggle("is-scrolled", window.scrollY > 14);
  updateHeader();
  window.addEventListener("scroll", updateHeader, { passive: true });

  menuToggle?.addEventListener("click", () => {
    const open = menuToggle.getAttribute("aria-expanded") === "true";
    menuToggle.setAttribute("aria-expanded", String(!open));
    mobileNav?.classList.toggle("is-open", !open);
  });
  $$("#mobile-nav a").forEach((a) => a.addEventListener("click", () => {
    menuToggle?.setAttribute("aria-expanded", "false");
    mobileNav?.classList.remove("is-open");
  }));

  /* ---------------------------------------------------------------- reveal */
  const revealEls = $$("[data-reveal]");
  if ("IntersectionObserver" in window) {
    const observer = new IntersectionObserver((entries) => {
      entries.forEach((entry) => {
        if (!entry.isIntersecting) return;
        const el = entry.target;
        const delay = Number(el.dataset.delay || 0);
        window.setTimeout(() => el.classList.add("is-visible"), delay);
        observer.unobserve(el);
      });
    }, { threshold: 0.1, rootMargin: "0px 0px -40px" });
    revealEls.forEach((el) => observer.observe(el));
  } else {
    revealEls.forEach((el) => el.classList.add("is-visible"));
  }

  /* ---------------------------------------------------------------- docs tabs */
  $$(".docs-tab").forEach((tab) => {
    tab.addEventListener("click", () => {
      const name = tab.dataset.tab;
      $$(".docs-tab").forEach((t) => {
        const active = t === tab;
        t.classList.toggle("is-active", active);
        t.setAttribute("aria-selected", String(active));
      });
      $$(".docs-code").forEach((panel) => panel.classList.toggle("is-active", panel.dataset.panel === name));
    });
  });

  const writeClipboard = async (text, button) => {
    try {
      await navigator.clipboard.writeText(text);
    } catch {
      const area = document.createElement("textarea");
      area.value = text;
      area.style.cssText = "position:fixed;opacity:0";
      document.body.appendChild(area);
      area.select();
      document.execCommand("copy");
      area.remove();
    }
    if (button) {
      const old = button.textContent;
      button.textContent = "copied";
      window.setTimeout(() => { button.textContent = old; }, 1200);
    }
  };

  $("[data-copy-active]")?.addEventListener("click", (event) => {
    const panel = $(".docs-code.is-active");
    writeClipboard(panel?.textContent.trim() || "", event.currentTarget);
  });
  $$("[data-copy-text]").forEach((button) => {
    button.addEventListener("click", () => writeClipboard(button.dataset.copyText || "", button));
  });

  /* ---------------------------------------------------------------- comparison */
  const cmpSource = $("#cmp-source");
  const cmpRender = $("#cmp-render");
  const cmpPlay = $("#cmp-play");
  const cmpRange = $("#cmp-range");
  const cmpTime = $("#cmp-time");
  const cmpMute = $("#cmp-mute");
  let cmpPlaying = false;

  const updateCmpAudioButton = () => {
    if (!cmpMute || !cmpRender) return;
    const muted = cmpRender.muted;
    cmpMute.classList.toggle("is-muted", muted);
    const label = muted ? "Unmute render audio" : "Mute render audio";
    cmpMute.setAttribute("aria-label", label);
    cmpMute.title = label;
  };
  if (cmpRender) cmpRender.muted = false;
  cmpMute?.addEventListener("click", () => {
    if (!cmpRender) return;
    cmpRender.muted = !cmpRender.muted;
    updateCmpAudioButton();
  });
  updateCmpAudioButton();

  const setCompareButton = () => cmpPlay?.classList.toggle("is-playing", cmpPlaying);

  const playComparison = async () => {
    if (!cmpRender || !cmpSource) return;
    cmpPlaying = true;
    setCompareButton();
    try {
      await Promise.all([cmpRender.play(), cmpSource.play()]);
    } catch {
      cmpPlaying = false;
      setCompareButton();
    }
  };
  const pauseComparison = () => {
    cmpPlaying = false;
    setCompareButton();
    cmpRender?.pause();
    cmpSource?.pause();
  };
  const toggleComparison = () => (cmpPlaying ? pauseComparison() : playComparison());

  cmpPlay?.addEventListener("click", toggleComparison);
  $$("[data-compare-toggle]").forEach((btn) => btn.addEventListener("click", toggleComparison));

  cmpRender?.addEventListener("timeupdate", () => {
    if (!cmpRender.duration) return;
    const pct = (cmpRender.currentTime / cmpRender.duration) * 100;
    if (cmpRange) cmpRange.value = String(pct);
    if (cmpTime) cmpTime.textContent = `${fmtTime(cmpRender.currentTime)} / ${fmtTime(cmpRender.duration)}`;
  });
  cmpRender?.addEventListener("loadedmetadata", () => {
    if (cmpTime) cmpTime.textContent = `${fmtTime(0)} / ${fmtTime(cmpRender.duration)}`;
  });
  cmpRange?.addEventListener("input", () => {
    const pct = Number(cmpRange.value) / 100;
    if (cmpRender?.duration) cmpRender.currentTime = pct * cmpRender.duration;
    if (cmpSource?.duration) cmpSource.currentTime = (pct * cmpRender.duration) % cmpSource.duration;
  });
  cmpRender?.addEventListener("click", toggleComparison);
  cmpSource?.addEventListener("click", toggleComparison);

  if ("IntersectionObserver" in window && cmpRender) {
    const cmpObserver = new IntersectionObserver((entries) => {
      entries.forEach((entry) => {
        if (!entry.isIntersecting && cmpPlaying) pauseComparison();
      });
    }, { threshold: 0.08 });
    const card = $(".compare-card");
    if (card) cmpObserver.observe(card);
  }

  /* ---------------------------------------------------------------- download metadata */
  (async () => {
    let buf = null;
    // Prefer the current main-branch source; fall back to the copy shipped with the site.
    try {
      const live = await fetch("https://raw.githubusercontent.com/tansecret115-dot/manjaros-tved/main/tved.c", { cache: "no-store" });
      if (live.ok) buf = await live.arrayBuffer();
    } catch { /* offline or blocked */ }
    if (!buf) {
      try {
        const local = await fetch("tved.c", { cache: "no-store" });
        if (local.ok) buf = await local.arrayBuffer();
      } catch { /* file:// fallback */ }
    }
    if (!buf) return;
    const sizeEl = $("#file-size");
    if (sizeEl) sizeEl.textContent = `${(buf.byteLength / 1024).toFixed(0)} KB`;
    try {
      const blobUrl = URL.createObjectURL(new Blob([buf], { type: "text/x-c" }));
      $$('a[href="tved.c"]').forEach((a) => a.setAttribute("href", blobUrl));
    } catch { /* direct link still works */ }
    if (window.crypto?.subtle) {
      const digest = await crypto.subtle.digest("SHA-256", buf);
      const hex = Array.from(new Uint8Array(digest)).map((b) => b.toString(16).padStart(2, "0")).join("");
      const hashEl = $("#file-hash");
      if (hashEl) hashEl.textContent = `${hex.slice(0, 16)}…`;
    }
  })();

  /* ---------------------------------------------------------------- effect compare cards */
  $$("[data-effect-compare]").forEach((el) => {
    const move = (event) => {
      const rect = el.getBoundingClientRect();
      const pct = clamp(((event.clientX - rect.left) / rect.width) * 100, 4, 96);
      el.style.setProperty("--split", `${pct}%`);
    };
    el.addEventListener("pointermove", (event) => {
      if (event.pointerType === "mouse" || event.pressure > 0) move(event);
    });
    el.addEventListener("pointerdown", (event) => {
      el.setPointerCapture?.(event.pointerId);
      move(event);
    });
  });

  /* ================================================================
     BROWSER LAB
     ================================================================ */

  const PRESETS = {
    newblue: `# tved browser lab — edit freely
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="fisheye:0.48,0.5,0.5" fx="duochrome:0.95,0.4,0.08,0.08,0.28,0.95,1" fx="aeghost:0.55,0.018,1,0.5,0.2"
audio 1 0 8 demo vol=0.8`,
    clean: `# clean pass-through
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360
audio 1 0 8 demo vol=0.8`,
    film: `# film grade
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="levels:0,0.02,0.98,0.01,1,1.12" fx="film:2" fx="vignette:0.5,0.85,0.6,0.5,0.5"
audio 1 0 8 demo vol=0.8`,
    pixel: `# pixel / duotone rack
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="pixelate:7" fx="duochrome:0.95,0.26,0.06,0.06,0.3,0.95,1"
audio 1 0 8 demo vol=0.8`,
    scan: `# scan / glow
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="wiggle:34,0.75,0.5" fx="glowpro:0.12,0.65,0,1,0.56,0.2,1" fx="vignette:0.42,1.1,0.6,0.5,0.5"
audio 1 0 8 demo vol=0.8`,
    lines: `# chalk line art
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #050506
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="linedraw:0,1,0.84,0.62,0.7"
audio 1 0 8 demo vol=0.8`,
    shadow3d: `# floating 3D shadow / roomscan card
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #1c232c
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="3dshadow:0.84,2,3,1,5,0.5,0.6"
audio 1 0 8 demo vol=0.8`,
    scanblur: `# scan-style linear light blur
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="linearblur:90,0.06"
audio 1 0 8 demo vol=0.8`,
    roomscan: `# roomscan-style layered panels
size 640x360
fps 30
length 8

media demo assets/demo-source.jpg

color 1 0 8 #07080b
video 2 0 8 demo x=0 y=0 w=640 h=360 fx="linearblur:90,0.02"
video 3 0 8 demo x=70 y=25 w=320 h=180 fx="3dshadow:0.94,2,3,1,4,0.35,0.55"
video 4 0 8 demo x=250 y=155 w=320 h=180 fx="3dshadow:0.94,2,3,1,4,0.35,0.55" fx="linearblur:0,0.02"
audio 1 0 8 demo vol=0.8`
  };

  const labSource = $("#lab-source");
  const labLines = $("#lab-lines");
  const labCanvas = $("#lab-canvas");
  const labCtx = labCanvas?.getContext("2d", { willReadFrequently: true });
  const labStatus = $("#lab-status-text");
  const labEditorMeta = $("#lab-editor-meta");
  const labResolution = $("#lab-resolution");
  const labTime = $("#lab-time");
  const labRange = $("#lab-range");
  const labPlay = $("#lab-play");
  const labPlayhead = () => $("#lab-playhead");
  const labTimeline = $("#lab-timeline");
  const labEffectCount = $("#lab-effect-count");
  const labDrop = $("#lab-drop");
  const labRender = $("#lab-render");
  const labStopRender = $("#lab-stop-render");
  const labDownloadVideo = $("#lab-download-video");
  const renderLogEl = $("#render-log");
  const renderStatusEl = $("#lab-render-status");
  const renderProgressEl = $("#lab-render-progress");

  const source = {
    kind: "demo",
    image: null,
    video: null,
    audio: null,
    demoAudio: null,
    ready: false,
    audioAvailable: false,
    imageUrl: null,
    avUrl: null
  };

  const state = {
    project: null,
    time: 0,
    playing: false,
    volume: 0.8,
    muted: false,
    lastTs: 0,
    lastDrawnTime: -1,
    dirty: true,
    previewW: 560,
    previewH: 315,
    rendering: false,
    lastRenderLog: 0,
    activeClipIdx: -1
  };

  let mediaRecorder = null;
  let recordChunks = [];
  let recordMime = "";
  let recordUrl = null;
  let recordCancelled = false;
  let audioContext = null;
  const audioDestinations = new WeakMap();

  const mediaPool = document.createElement("div");
  mediaPool.id = "lab-media-pool";
  mediaPool.className = "media-pool";
  mediaPool.setAttribute("aria-hidden", "true");
  document.body.appendChild(mediaPool);

  const scratch = document.createElement("canvas");
  const scratchCtx = scratch.getContext("2d", { willReadFrequently: true });

  function parseColor(value, fallback = [255, 122, 24]) {
    if (!value) return fallback;
    let v = String(value).trim();
    if (v[0] !== "#") {
      const named = { black: "#000000", white: "#ffffff", red: "#ff0000", orange: "#ff7a18", yellow: "#ffff00", green: "#00ff00", blue: "#0000ff", grey: "#808080", gray: "#808080" };
      v = named[v.toLowerCase()] || v;
    }
    if (v[0] !== "#") return fallback;
    let h = v.slice(1);
    if (h.length === 3) h = h.split("").map((c) => c + c).join("");
    if (h.length !== 6 && h.length !== 8) return fallback;
    return [parseInt(h.slice(0, 2), 16), parseInt(h.slice(2, 4), 16), parseInt(h.slice(4, 6), 16)];
  }

  function stripComment(line) {
    let quote = null;
    for (let i = 0; i < line.length; i++) {
      const ch = line[i];
      if (quote) {
        if (ch === quote && line[i - 1] !== "\\") quote = null;
        continue;
      }
      if (ch === '"' || ch === "'") { quote = ch; continue; }
      if (ch === "#" && (i === 0 || /\s/.test(line[i - 1]))) {
        const rest = line.slice(i + 1);
        if (/^[0-9a-fA-F]{3,8}(?:\s|$)/.test(rest)) continue;
        return line.slice(0, i);
      }
    }
    return line;
  }

  function tokenize(line) {
    const out = [];
    let cur = "";
    let quote = null;
    for (let i = 0; i < line.length; i++) {
      const ch = line[i];
      if (quote) {
        if (ch === quote && line[i - 1] !== "\\") { quote = null; continue; }
        cur += ch;
        continue;
      }
      if (ch === '"' || ch === "'") { quote = ch; continue; }
      if (/\s/.test(ch)) {
        if (cur) { out.push(cur); cur = ""; }
        continue;
      }
      cur += ch;
    }
    if (cur) out.push(cur);
    return out;
  }

  function parseEffect(spec) {
    const colon = spec.indexOf(":");
    const name = (colon < 0 ? spec : spec.slice(0, colon)).trim().toLowerCase();
    const raw = colon < 0 ? "" : spec.slice(colon + 1);
    const params = raw ? raw.split(",").map((v) => Number.parseFloat(v)).filter((v) => Number.isFinite(v)) : [];
    return { name, params };
  }

  function parseProject(text) {
    const project = {
      width: 640, height: 360, fps: 30, length: 8,
      clips: [], media: new Map(), outputfx: [], errors: []
    };
    const rawLines = text.split(/\r?\n/);
    for (let ln = 0; ln < rawLines.length; ln++) {
      const clean = stripComment(rawLines[ln]).trim();
      if (!clean) continue;
      const tokens = tokenize(clean);
      if (!tokens.length) continue;
      const key = tokens[0].toLowerCase();
      if (key === "size") {
        const m = (tokens[1] || "").match(/^(\d+)x(\d+)$/i);
        if (m) { project.width = Number(m[1]); project.height = Number(m[2]); }
      } else if (key === "fps") {
        const v = Number.parseFloat(tokens[1]);
        if (Number.isFinite(v) && v > 0) project.fps = v;
      } else if (key === "length") {
        const v = Number.parseFloat(tokens[1]);
        if (Number.isFinite(v) && v > 0) project.length = v;
      } else if (key === "media") {
        if (tokens[1]) project.media.set(tokens[1], tokens.slice(2).join(" ") || tokens[1]);
      } else if (key === "outputfx") {
        const spec = tokens.slice(1).join(" ");
        if (spec) project.outputfx.push(parseEffect(spec));
      } else if (key === "video" || key === "color" || key === "text" || key === "audio") {
        const track = Number.parseInt(tokens[1], 10);
        const start = Number.parseFloat(tokens[2]);
        const len = Number.parseFloat(tokens[3]);
        if (!Number.isFinite(track) || !Number.isFinite(start) || !Number.isFinite(len)) continue;
        const clip = {
          type: key, track, start, length: len, idx: project.clips.length,
          name: tokens[4] || "",
          text: key === "text" ? (tokens[4] || "") : "",
          color: key === "color" ? (tokens[4] || "#ff7a18") : "#ff7a18",
          fx: [],
          opts: {}
        };
        let startAt = 5;
        if (key === "text") startAt = 5;
        if (key === "color") startAt = 5;
        for (let i = startAt; i < tokens.length; i++) {
          const tok = tokens[i];
          const eq = tok.indexOf("=");
          if (eq < 0) continue;
          const k = tok.slice(0, eq).toLowerCase();
          const v = tok.slice(eq + 1);
          if (k === "fx") {
            clip.fx.push(parseEffect(v));
          } else if (k === "hue" || k === "sat" || k === "invert" || k === "brightness" || k === "contrast") {
            clip.fx.push({ name: k, params: [Number.parseFloat(v) || 0] });
          } else {
            clip.opts[k] = v;
          }
        }
        // text/image shorthand options that appear without "=" are ignored.
        project.clips.push(clip);
      }
    }
    const maxEnd = project.clips.reduce((m, c) => Math.max(m, c.start + c.length), 0);
    if (!Number.isFinite(project.length) || project.length < maxEnd) project.length = Math.max(project.length, maxEnd, 1);
    project.clips.sort((a, b) => a.track - b.track || a.start - b.start);
    return project;
  }

  function updateLineNumbers() {
    if (!labSource || !labLines) return;
    const count = labSource.value.split("\n").length;
    let text = "";
    for (let i = 1; i <= count; i++) text += i + "\n";
    if (labLines.textContent !== text) labLines.textContent = text;
    labLines.scrollTop = labSource.scrollTop;
  }

  function updateEditorMeta() {
    const p = state.project;
    if (!p) return;
    const fx = p.clips.reduce((n, c) => n + c.fx.length, 0);
    if (labEditorMeta) labEditorMeta.textContent = `${p.width}×${p.height} · ${p.fps} fps · ${p.length.toFixed(1)} s`;
    if (labResolution) labResolution.textContent = `${p.width}×${p.height} · preview ${state.previewW}×${state.previewH}`;
    if (labEffectCount) labEffectCount.textContent = `${fx} effect${fx === 1 ? "" : "s"}`;
    if (labStatus) labStatus.textContent = `project parsed · ${p.clips.length} clip${p.clips.length === 1 ? "" : "s"}`;
    if (labRange) {
      labRange.max = String(p.length);
      if (Number(labRange.value) > p.length) labRange.value = String(p.length);
    }
  }

  function rebuildTimeline() {
    if (!labTimeline || !state.project) return;
    const p = state.project;
    const old = labTimeline.querySelector(".lab-playhead");
    const playheadLeft = old ? old.style.left : "0%";
    labTimeline.innerHTML = "";
    const tracks = new Map();
    p.clips.forEach((c) => {
      const key = `${c.type}:${c.track}`;
      if (!tracks.has(key)) tracks.set(key, tracks.size);
      const idx = tracks.get(key);
      const el = document.createElement("div");
      el.className = `tl-clip ${c.type}`;
      el.style.setProperty("--x", `${(c.start / p.length) * 100}%`);
      el.style.setProperty("--w", `${Math.max(0.4, (c.length / p.length) * 100)}%`);
      el.style.setProperty("--top", `${3 + (idx % 4) * 8}px`);
      labTimeline.appendChild(el);
    });
    const playhead = document.createElement("div");
    playhead.className = "lab-playhead";
    playhead.id = "lab-playhead";
    playhead.style.left = playheadLeft;
    labTimeline.appendChild(playhead);
  }

  function setProjectFromText(text, { resetTime = false } = {}) {
    if (state.rendering) return false;
    try {
      const parsed = parseProject(text);
      if (!parsed.clips.length) throw new Error("no clips found");
      state.project = parsed;
      state.previewW = Math.max(320, Math.min(640, parsed.width));
      state.previewH = Math.round(state.previewW * parsed.height / parsed.width);
      labCanvas.width = state.previewW;
      labCanvas.height = state.previewH;
      if (resetTime || state.time > parsed.length) state.time = 0;
      updateEditorMeta();
      rebuildTimeline();
      state.lastDrawnTime = -1;
      state.activeClipIdx = -1;
      state.dirty = true;
      syncPreviewAudio(state.time);
      return true;
    } catch (err) {
      if (labStatus) labStatus.textContent = `parse error: ${err.message}`;
      return false;
    }
  }

  function fitProjectToMediaDuration(duration) {
    if (!state.project || !labSource || !Number.isFinite(duration) || duration <= 0) return;
    const oldLength = state.project.length;
    if (duration <= oldLength + 0.02) return;
    let text = labSource.value;
    let replacedLength = false;
    text = text.replace(/^(\s*length\s+)([0-9.]+)(.*)$/m, (_m, pre, _val, rest) => {
      replacedLength = true;
      return `${pre}${duration.toFixed(3)}${rest}`;
    });
    if (!replacedLength) {
      text = text.replace(/^(\s*fps\s+[0-9.]+.*)$/m, `$1\nlength ${duration.toFixed(3)}`);
    }
    text = text.split("\n").map((line) => {
      const clean = stripComment(line).trim();
      if (!clean) return line;
      const tokens = tokenize(clean);
      if (!tokens.length || !["video", "audio", "color", "text"].includes(tokens[0])) return line;
      const start = Number.parseFloat(tokens[2]);
      const len = Number.parseFloat(tokens[3]);
      if (!Number.isFinite(start) || !Number.isFinite(len)) return line;
      if (Math.abs(start + len - oldLength) > 0.03) return line;
      return line.replace(/^(\s*(?:video|audio|color|text)\s+\S+\s+\S+\s+)([0-9.]+)(.*)$/, (_m, pre, _val, rest) =>
        `${pre}${duration.toFixed(3)}${rest}`);
    }).join("\n");
    if (text === labSource.value) return;
    labSource.value = text;
    updateLineNumbers();
    setProjectFromText(text, { resetTime: false });
    if (labStatus) labStatus.textContent = `project fitted to ${fmtTime(duration, 2)}`;
  }

  function makeCanvas(w, h) {
    const c = document.createElement("canvas");
    c.width = w;
    c.height = h;
    return c;
  }

  function resetScratch(w, h) {
    if (scratch.width !== w) scratch.width = w;
    if (scratch.height !== h) scratch.height = h;
  }

  function drawProcedural(ctx, time, w, h) {
    const t = time;
    const grad = ctx.createLinearGradient(0, 0, w, h);
    grad.addColorStop(0, "#090a10");
    grad.addColorStop(0.5, "#150d09");
    grad.addColorStop(1, "#07080c");
    ctx.fillStyle = grad;
    ctx.fillRect(0, 0, w, h);
    // grid
    ctx.strokeStyle = "rgba(255,255,255,.06)";
    ctx.lineWidth = 1;
    for (let x = 0; x < w; x += Math.max(24, w / 20)) {
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, h); ctx.stroke();
    }
    for (let y = 0; y < h; y += Math.max(24, h / 14)) {
      ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
    }
    // moving glow and rings
    const cx = w * 0.68 + Math.sin(t * 0.4) * w * 0.08;
    const cy = h * 0.5 + Math.cos(t * 0.31) * h * 0.08;
    const rg = ctx.createRadialGradient(cx, cy, 0, cx, cy, w * 0.46);
    rg.addColorStop(0, "rgba(255,122,24,.26)");
    rg.addColorStop(0.38, "rgba(255,122,24,.06)");
    rg.addColorStop(1, "rgba(255,122,24,0)");
    ctx.fillStyle = rg;
    ctx.fillRect(0, 0, w, h);
    for (let i = 0; i < 3; i++) {
      ctx.strokeStyle = `rgba(255,195,90,${0.08 - i * 0.015})`;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.arc(cx, cy, (w * 0.13) + i * (w * 0.055) + Math.sin(t + i) * 4, 0, Math.PI * 2);
      ctx.stroke();
    }
    // wordmark
    ctx.fillStyle = "#f3efe6";
    ctx.font = `700 ${Math.round(w * 0.135)}px "Space Grotesk", sans-serif`;
    ctx.textBaseline = "middle";
    ctx.fillText("tved", w * 0.08, h * 0.46);
    ctx.fillStyle = "#ff9b45";
    ctx.font = `600 ${Math.round(w * 0.026)}px "JetBrains Mono", monospace`;
    ctx.fillText("BROWSER LAB / CANVAS PREVIEW", w * 0.085, h * 0.62);
    ctx.fillStyle = "rgba(255,255,255,.16)";
    ctx.font = `500 ${Math.round(w * 0.018)}px "JetBrains Mono", monospace`;
    ctx.fillText("single-file C video editor", w * 0.085, h * 0.69);
  }

  function drawSourceInto(ctx, clip, time, filter) {
    const w = ctx.canvas.width;
    const h = ctx.canvas.height;
    const p = state.project;
    const scale = w / p.width;
    const x = Number.parseFloat(clip.opts.x ?? 0) * scale;
    const y = Number.parseFloat(clip.opts.y ?? 0) * scale;
    const cw = Number.parseFloat(clip.opts.w ?? p.width) * scale;
    const ch = Number.parseFloat(clip.opts.h ?? p.height) * scale;

    ctx.save();
    ctx.filter = filter || "none";
    ctx.beginPath();
    ctx.rect(x, y, cw, ch);
    ctx.clip();

    const flip = (clip.opts.flip || "").toLowerCase();
    const flipH = flip.includes("h");
    const flipV = flip.includes("v");

    const media = source.video || source.image;
    if (!media) {
      drawProcedural(ctx, time, w, h);
      ctx.restore();
      return;
    }

    const iw = source.video ? (source.video.videoWidth || 16) : (source.image?.naturalWidth || 16);
    const ih = source.video ? (source.video.videoHeight || 9) : (source.image?.naturalHeight || 9);
    const cover = Math.max(cw / iw, ch / ih);
    let sw = cw / cover;
    let sh = ch / cover;

    // Pan/Crop: win = centreX, centreY, width, height in source pixels
    if (clip.opts.win) {
      const win = String(clip.opts.win).split(",").map(Number);
      if (win.length >= 4 && win.every(Number.isFinite) && win[2] > 0 && win[3] > 0) {
        sw = win[2];
        sh = win[3];
      }
    }

    let sx = (iw - sw) / 2;
    let sy = (ih - sh) / 2;
    if (clip.opts.win) {
      const win = String(clip.opts.win).split(",").map(Number);
      if (win.length >= 2) { sx = win[0] - sw / 2; sy = win[1] - sh / 2; }
    }

    // gentle Ken Burns for still images so the preview has life
    let zoom = 1;
    if (source.kind !== "video") {
      const local = time - clip.start;
      zoom = 1 + Math.sin(local * 0.38 + 0.4) * 0.012;
    }
    sx += (sw - sw / zoom) / 2;
    sy += (sh - sh / zoom) / 2;
    sw /= zoom;
    sh /= zoom;

    ctx.translate(x + (flipH ? cw : 0), y + (flipV ? ch : 0));
    ctx.scale(flipH ? -1 : 1, flipV ? -1 : 1);
    try {
      ctx.drawImage(media, sx, sy, sw, sh, 0, 0, cw, ch);
    } catch {
      drawProcedural(ctx, time, w, h);
    }
    ctx.restore();
  }

  function buildFilter(fxList) {
    const parts = [];
    for (const fx of fxList) {
      const [a = 0, b = 1, c = 1] = fx.params;
      switch (fx.name) {
        case "invert": parts.push(`invert(${clamp(a || 1, 0, 1)})`); break;
        case "gray": case "bw": case "blackandwhite": parts.push(`grayscale(${clamp(a || 1, 0, 1)})`); break;
        case "sepia": parts.push(`sepia(${clamp(a || 1, 0, 1)})`); break;
        case "hue": parts.push(`hue-rotate(${a}deg)`); break;
        case "hsl": parts.push(`hue-rotate(${a * 360}deg) saturate(${Math.max(0, b)}) brightness(${Math.max(0, c)})`); break;
        case "sat": parts.push(`saturate(${Math.max(0, a)})`); break;
        case "bricon": parts.push(`brightness(${clamp(1 + a, 0, 3)}) contrast(${clamp(1 + b, 0, 3)})`); break;
        case "brightness": parts.push(`brightness(${Math.max(0, 1 + a / 100)})`); break;
        case "contrast": parts.push(`contrast(${Math.max(0, 1 + a / 100)})`); break;
        case "blur": case "gblur": case "gaussianblur": parts.push(`blur(${clamp(a, 0, 40)}px)`); break;
        case "film": parts.push("contrast(1.08) saturate(0.88) sepia(0.12)"); break;
      }
    }
    return parts.join(" ") || "none";
  }

  function getPixels(canvas) {
    const ctx = canvas.getContext("2d", { willReadFrequently: true });
    return ctx.getImageData(0, 0, canvas.width, canvas.height);
  }

  function pixelMap(canvas, fn) {
    const img = getPixels(canvas);
    fn(img.data, canvas.width, canvas.height);
    const out = makeCanvas(canvas.width, canvas.height);
    out.getContext("2d").putImageData(img, 0, 0);
    return out;
  }

  function warpFisheye(canvas, fx) {
    const amount = clamp(fx.params[0] ?? 0.5, -1, 1);
    if (Math.abs(amount) < 0.001) return canvas;
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    const cx = (fx.params[1] ?? 0.5) * w;
    const cy = (fx.params[2] ?? 0.5) * h;
    const maxR = Math.hypot(Math.max(cx, w - cx), Math.max(cy, h - cy));
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const dx = x - cx, dy = y - cy;
        const r = Math.hypot(dx, dy) / maxR;
        const f = 1 - amount * 0.72 * (1 - r * r);
        const sx = clamp(Math.round(cx + dx * f), 0, w - 1);
        const sy = clamp(Math.round(cy + dy * f), 0, h - 1);
        const si = (sy * w + sx) * 4;
        const di = (y * w + x) * 4;
        dst[di] = src[si]; dst[di + 1] = src[si + 1]; dst[di + 2] = src[si + 2]; dst[di + 3] = src[si + 3];
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applyLevels(canvas, fx) {
    const channel = Math.round(fx.params[0] || 0);
    const lo = clamp(fx.params[1] ?? 0, 0, 1);
    const hi = clamp(fx.params[2] ?? 1, 0, 1);
    const outLo = clamp(fx.params[3] ?? 0, 0, 1);
    const outHi = clamp(fx.params[4] ?? 1, 0, 1);
    const gamma = Math.max(0.01, fx.params[5] ?? 1);
    const range = Math.max(1e-5, hi - lo);
    const lut = new Uint8ClampedArray(256);
    for (let i = 0; i < 256; i++) {
      const v = clamp((i / 255 - lo) / range, 0, 1);
      lut[i] = Math.round((outLo + Math.pow(v, 1 / gamma) * (outHi - outLo)) * 255);
    }
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        if (channel === 0 || channel === 1) data[i] = lut[data[i]];
        if (channel === 0 || channel === 2) data[i + 1] = lut[data[i + 1]];
        if (channel === 0 || channel === 3) data[i + 2] = lut[data[i + 2]];
      }
    });
  }

  function applyDuochrome(canvas, fx) {
    const c0 = [0, 0, 0], c1 = [255, 255, 255];
    const a = fx.params;
    if (a.length >= 6) {
      for (let i = 0; i < 3; i++) { c0[i] = clamp(a[i], 0, 1) * 255; c1[i] = clamp(a[i + 3], 0, 1) * 255; }
    }
    const mix = clamp(a[6] ?? 1, 0, 1);
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        const lum = (0.299 * data[i] + 0.587 * data[i + 1] + 0.114 * data[i + 2]) / 255;
        const r = c0[0] + (c1[0] - c0[0]) * lum;
        const g = c0[1] + (c1[1] - c0[1]) * lum;
        const b = c0[2] + (c1[2] - c0[2]) * lum;
        data[i] = data[i] * (1 - mix) + r * mix;
        data[i + 1] = data[i + 1] * (1 - mix) + g * mix;
        data[i + 2] = data[i + 2] * (1 - mix) + b * mix;
      }
    });
  }

  function applyChroma(canvas, fx) {
    const p = fx.params;
    const kr = clamp(p[0] ?? 0.16, 0, 1), kg = clamp(p[1] ?? 0.956, 0, 1), kb = clamp(p[2] ?? 0.094, 0, 1);
    const low = clamp(p[3] ?? 0.1, 0, 1), high = clamp(p[4] ?? 0.9, 0, 1);
    const showMask = Boolean(p[6]);
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        const r = data[i] / 255, g = data[i + 1] / 255, b = data[i + 2] / 255;
        const d = Math.sqrt((r - kr) ** 2 + (g - kg) ** 2 + (b - kb) ** 2);
        const a = clamp((d - low) / Math.max(1e-5, high - low), 0, 1);
        if (showMask) {
          data[i] = data[i + 1] = data[i + 2] = a * 255;
        }
        data[i + 3] = Math.round(a * data[i + 3]);
      }
    });
  }

  function applyLineDraw(canvas, fx) {
    const mode = Math.round(fx.params[0] || 0);
    const strength = clamp(fx.params[4] ?? 0.65, 0.02, 1);
    const tint = [clamp(fx.params[1] ?? 1, 0, 1), clamp(fx.params[2] ?? 0.85, 0, 1), clamp(fx.params[3] ?? 0.65, 0, 1)];
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    const lumAt = (x, y) => {
      x = clamp(x, 0, w - 1); y = clamp(y, 0, h - 1);
      const i = (y * w + x) * 4;
      return 0.299 * src[i] + 0.587 * src[i + 1] + 0.114 * src[i + 2];
    };
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const gx = -lumAt(x - 1, y - 1) - 2 * lumAt(x - 1, y) - lumAt(x - 1, y + 1)
          + lumAt(x + 1, y - 1) + 2 * lumAt(x + 1, y) + lumAt(x + 1, y + 1);
        const gy = -lumAt(x - 1, y - 1) - 2 * lumAt(x, y - 1) - lumAt(x + 1, y - 1)
          + lumAt(x - 1, y + 1) + 2 * lumAt(x, y + 1) + lumAt(x + 1, y + 1);
        const edge = clamp(Math.hypot(gx, gy) * strength * 0.9, 0, 255);
        const i = (y * w + x) * 4;
        if (mode === 1) {
          const v = 255 - edge;
          dst[i] = dst[i + 1] = dst[i + 2] = v;
        } else {
          dst[i] = edge * tint[0];
          dst[i + 1] = edge * tint[1];
          dst[i + 2] = edge * tint[2];
        }
        dst[i + 3] = 255;
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applyPixelate(canvas, fx) {
    const block = Math.max(1, Math.round(fx.params[0] ?? 8));
    const w = canvas.width, h = canvas.height;
    const sw = Math.max(1, Math.round(w / block)), sh = Math.max(1, Math.round(h / block));
    const small = makeCanvas(sw, sh);
    const sctx = small.getContext("2d");
    sctx.imageSmoothingEnabled = false;
    sctx.drawImage(canvas, 0, 0, sw, sh);
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    octx.imageSmoothingEnabled = false;
    octx.drawImage(small, 0, 0, w, h);
    return out;
  }

  function applyRadialPixelate(canvas, fx) {
    const p = fx.params;
    const level = clamp(p[0] ?? 0.5, 0, 1);
    if (level <= 0.0001) return canvas;
    // tved stores level,cx,cy,type; keep type at index 3.
    const type = Math.round(p[3] ?? 0);
    const w = canvas.width, h = canvas.height;
    const cx = clamp(p[1] ?? 0.5, 0, 1) * w, cy = clamp(p[2] ?? 0.5, 0, 1) * h;
    const keep = 1 - level;
    let nr = Math.max(4, Math.round((type ? 30 : 80) * keep));
    let nt = Math.max(type ? 16 : 8, Math.round((type ? 320 : 100) * keep));
    const maxr = Math.max(1, Math.hypot(Math.max(cx, w - cx), Math.max(cy, h - cy)));
    const cells = nr * nt;
    const sumR = new Float64Array(cells), sumG = new Float64Array(cells), sumB = new Float64Array(cells);
    const sumA = new Float64Array(cells), count = new Uint32Array(cells);
    const src = getPixels(canvas).data;
    const binOf = (x, y) => {
      const dx = x + 0.5 - cx, dy = y + 0.5 - cy;
      const th = Math.atan2(dy, dx);
      let rb = Math.floor((Math.hypot(dx, dy) / maxr) * nr);
      let tb = Math.floor(((th + Math.PI) / (Math.PI * 2)) * nt);
      if (rb < 0) rb = 0; else if (rb >= nr) rb = nr - 1;
      if (tb < 0) tb = 0; else if (tb >= nt) tb = nt - 1;
      return rb * nt + tb;
    };
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const b = binOf(x, y), i = (y * w + x) * 4;
        sumR[b] += src[i]; sumG[b] += src[i + 1]; sumB[b] += src[i + 2]; sumA[b] += src[i + 3];
        count[b]++;
      }
    }
    const avgR = new Float64Array(cells), avgG = new Float64Array(cells), avgB = new Float64Array(cells), avgA = new Float64Array(cells);
    for (let i = 0; i < cells; i++) {
      const n = count[i] || 1;
      avgR[i] = sumR[i] / n; avgG[i] = sumG[i] / n; avgB[i] = sumB[i] / n; avgA[i] = sumA[i] / n;
    }
    return pixelMap(canvas, (data) => {
      for (let y = 0; y < h; y++) {
        for (let x = 0; x < w; x++) {
          const b = binOf(x, y), i = (y * w + x) * 4;
          data[i] = avgR[b]; data[i + 1] = avgG[b]; data[i + 2] = avgB[b]; data[i + 3] = avgA[b];
        }
      }
    });
  }

  function applyMirror(canvas, fx) {
    const mode = Math.round(fx.params[0] ?? 1);
    const w = canvas.width, h = canvas.height;
    const out = makeCanvas(w, h);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    ctx.save();
    if (mode === 1 || mode === 3) {
      ctx.translate(w, 0);
      ctx.scale(-1, 1);
      ctx.drawImage(canvas, 0, 0, Math.ceil(w / 2), h, 0, 0, Math.ceil(w / 2), h);
    }
    if (mode === 4 || mode === 3) {
      ctx.setTransform(1, 0, 0, 1, 0, 0);
      ctx.translate(0, h);
      ctx.scale(1, -1);
      ctx.drawImage(canvas, 0, 0, w, Math.ceil(h / 2), 0, 0, w, Math.ceil(h / 2));
    }
    ctx.restore();
    return out;
  }

  function applyBlurComposite(canvas, radius, amount) {
    if (amount <= 0) return canvas;
    const w = canvas.width, h = canvas.height;
    const blurred = makeCanvas(w, h);
    const bctx = blurred.getContext("2d");
    bctx.filter = `blur(${Math.max(0.5, radius)}px)`;
    bctx.drawImage(canvas, 0, 0);
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    octx.drawImage(canvas, 0, 0);
    octx.globalCompositeOperation = "screen";
    octx.globalAlpha = clamp(amount, 0, 1);
    octx.drawImage(blurred, 0, 0);
    octx.globalCompositeOperation = "source-over";
    octx.globalAlpha = 1;
    return out;
  }

  function applyWiggle(canvas, fx, time) {
    const amount = clamp(fx.params[0] ?? 20, 0, 100) / 100;
    if (amount <= 0) return canvas;
    const freq = clamp(fx.params[1] ?? 1, 0.05, 50);
    const speed = clamp(fx.params[2] ?? 0.5, 0, 20);
    const w = canvas.width, h = canvas.height;
    const out = makeCanvas(w, h);
    const ctx = out.getContext("2d");
    const strip = Math.max(2, Math.round(h / 90));
    for (let y = 0; y < h; y += strip) {
      const dx = Math.sin((y / h) * Math.PI * 2 * freq + time * speed * Math.PI * 2) * amount * w * 0.12;
      ctx.drawImage(canvas, 0, y, w, strip, dx, y, w, strip);
    }
    return out;
  }

  function applyVignette(canvas, fx) {
    const strength = clamp(fx.params[0] ?? 0.5, 0, 1);
    if (strength <= 0) return canvas;
    const radius = clamp(fx.params[1] ?? 0.9, 0, 2);
    const cx = clamp(fx.params[3] ?? 0.5, 0, 1) * canvas.width;
    const cy = clamp(fx.params[4] ?? 0.5, 0, 1) * canvas.height;
    const out = makeCanvas(canvas.width, canvas.height);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    const maxR = Math.hypot(Math.max(cx, canvas.width - cx), Math.max(cy, canvas.height - cy));
    const grad = ctx.createRadialGradient(cx, cy, maxR * 0.12 * radius, cx, cy, maxR * Math.max(0.2, radius));
    grad.addColorStop(0, "rgba(0,0,0,0)");
    grad.addColorStop(1, `rgba(0,0,0,${strength})`);
    ctx.fillStyle = grad;
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    return out;
  }

  function applyBorder(canvas, fx) {
    const p = fx.params;
    const type = Math.round(p[0] ?? 2);
    const size = clamp(p[1] ?? 0.1, 0, 1);
    if (size <= 1e-5) return canvas;
    const w = canvas.width, h = canvas.height;
    const t = size * Math.min(w, h) * 0.5;
    const feather = type === 1 ? Math.max(1, t * 0.5) : 1e-3;
    const angle = (p[2] ?? 325) * Math.PI / 180;
    const cr = clamp(p[3] ?? 1, 0, 1), cg = clamp(p[4] ?? 1, 0, 1);
    const cb = clamp(p[5] ?? 1, 0, 1), ca = clamp(p[6] ?? 1, 0, 1);
    const bevel = type === 0;
    return pixelMap(canvas, (data) => {
      for (let y = 0; y < h; y++) {
        for (let x = 0; x < w; x++) {
          const d = Math.min(x, y, w - 1 - x, h - 1 - y);
          const mask = clamp((t - d) / feather, 0, 1);
          if (mask <= 0) continue;
          const shade = bevel
            ? clamp(0.55 + 0.45 * (0.5 + 0.5 * (Math.cos(angle) * (2 * x / w - 1) + Math.sin(angle) * (2 * y / h - 1))), 0, 1)
            : 1;
          const i = (y * w + x) * 4;
          data[i] = clamp(data[i] * (1 - mask) + cr * 255 * mask * shade, 0, 255);
          data[i + 1] = clamp(data[i + 1] * (1 - mask) + cg * 255 * mask * shade, 0, 255);
          data[i + 2] = clamp(data[i + 2] * (1 - mask) + cb * 255 * mask * shade, 0, 255);
          data[i + 3] = clamp(data[i + 3] * (1 - mask) + ca * 255 * mask, 0, 255);
        }
      }
    });
  }

  function applyFilm(canvas, fx, time) {
    const id = Math.round(fx.params[0] ?? 0);
    const out = makeCanvas(canvas.width, canvas.height);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    const overlay = ctx.createLinearGradient(0, 0, canvas.width, canvas.height);
    if (id === 2) {
      overlay.addColorStop(0, "rgba(90,44,10,.20)");
      overlay.addColorStop(1, "rgba(10,16,32,.20)");
    } else if (id === 3) {
      overlay.addColorStop(0, "rgba(80,100,255,.18)");
      overlay.addColorStop(1, "rgba(255,80,180,.10)");
    } else {
      overlay.addColorStop(0, "rgba(255,170,80,.10)");
      overlay.addColorStop(1, "rgba(30,40,80,.10)");
    }
    ctx.fillStyle = overlay;
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    return applyVignette(out, { params: [0.3, 1.05, 0.6, 0.5, 0.5] });
  }

  function applyTV(canvas, fx, time) {
    const out = makeCanvas(canvas.width, canvas.height);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    ctx.fillStyle = "rgba(0,0,0,.14)";
    for (let y = 0; y < canvas.height; y += 3) ctx.fillRect(0, y, canvas.width, 1);
    const shift = Math.sin(time * 8) * 1.5;
    ctx.strokeStyle = "rgba(255,255,255,.08)";
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(0, canvas.height * 0.3 + shift);
    ctx.lineTo(canvas.width, canvas.height * 0.3 + shift);
    ctx.stroke();
    return out;
  }

  function applyLinearBlur(canvas, fx) {
    const angle = (fx.params[0] ?? 90) * Math.PI / 180;
    const amount = clamp(fx.params[1] ?? 0.05, 0, 0.5);
    if (amount <= 0.0001) return canvas;
    const w = canvas.width, h = canvas.height;
    const out = makeCanvas(w, h);
    const ctx = out.getContext("2d");
    const reach = amount * Math.hypot(w, h);
    const steps = 17;
    ctx.globalCompositeOperation = "lighter";
    ctx.globalAlpha = 1 / steps;
    for (let i = -8; i <= 8; i++) {
      const d = (i / 8) * reach;
      ctx.drawImage(canvas, Math.cos(angle) * d, Math.sin(angle) * d);
    }
    ctx.globalCompositeOperation = "source-over";
    ctx.globalAlpha = 1;
    return out;
  }

  function warpPixels(canvas, mapper, transparentInvalid = false) {
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const p = mapper((x + 0.5) / w, (y + 0.5) / h);
        const di = (y * w + x) * 4;
        if (!p || p.su < 0 || p.su > 1 || p.sv < 0 || p.sv > 1) {
          dst[di] = dst[di + 1] = dst[di + 2] = 0;
          dst[di + 3] = transparentInvalid ? 0 : 255;
          continue;
        }
        const sx = clamp(Math.round(p.su * w - 0.5), 0, w - 1);
        const sy = clamp(Math.round(p.sv * h - 0.5), 0, h - 1);
        const si = (sy * w + sx) * 4;
        dst[di] = src[si];
        dst[di + 1] = src[si + 1];
        dst[di + 2] = src[si + 2];
        dst[di + 3] = src[si + 3];
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applySwirl(canvas, fx) {
    const amount = fx.params[0] ?? 0;
    const cx = 0.5 + 0.5 * (fx.params[1] ?? 0);
    const cy = 0.5 - 0.5 * (fx.params[2] ?? 0);
    const sx = 0.5 * Math.max(Math.abs(fx.params[3] ?? 1), 0.001);
    const sy = 0.5 * Math.max(Math.abs(fx.params[4] ?? 1), 0.001);
    return warpPixels(canvas, (u, v) => {
      const dx = (u - cx) / sx, dy = (v - cy) / sy;
      const rr = Math.sqrt(dx * dx + dy * dy);
      const ff = clamp(1 - rr, 0, 1);
      const th = -15 * amount * ff * ff;
      const cs = Math.cos(th), sn = Math.sin(th);
      return { su: cx + (cs * dx - sn * dy) * sx, sv: cy + (sn * dx + cs * dy) * sy };
    });
  }

  function applyPinch(canvas, fx) {
    const amount = fx.params[0] ?? 0;
    const cx = fx.params[1] ?? 0.5;
    const cy = fx.params[2] ?? 0.5;
    const rx = 0.5 * Math.max(Math.abs(fx.params[3] ?? 1), 0.001);
    const ry = 0.5 * Math.max(Math.abs(fx.params[4] ?? 1), 0.001);
    return warpPixels(canvas, (u, v) => {
      const dx = u - cx, dy = v - cy;
      const rr = Math.sqrt((dx / rx) * (dx / rx) + (dy / ry) * (dy / ry));
      let hh = rr < 1 ? Math.cos(Math.PI * 0.5 * rr) : 0;
      hh *= hh;
      return { su: cx + dx * (1 - 0.8 * amount * hh), sv: cy + dy * (1 - 0.8 * amount * hh) };
    });
  }

  function applyWave(canvas, fx) {
    const p = fx.params;
    const fx1 = p[0] ?? 0, fy = p[1] ?? 0, ax = p[2] ?? 0, ay = p[3] ?? 0, phx = p[4] ?? 0, phy = p[5] ?? 0;
    return warpPixels(canvas, (u, v) => ({
      su: u + ax * Math.sin(Math.PI * fx1 * v + phx),
      sv: v + ay * Math.sin(Math.PI * fy * u + phy)
    }));
  }

  function applyDeform(canvas, fx) {
    const p = fx.params;
    const A = p[0] ?? 0, fl = (p[1] ?? 0) !== 0 ? 1 : 0;
    const kT = 1 - A * (p[6] ?? 0), kB = 1 - A * (p[7] ?? 0);
    const kL = 1 - A * (p[8] ?? 0), kR = 1 - A * (p[9] ?? 0);
    const exL = -0.5 * A * (p[12] ?? 0) * fl, exR = -0.5 * A * (p[13] ?? 0) * fl;
    const eyT = 0.5 * A * (p[10] ?? 0) * fl, eyB = 0.5 * A * (p[11] ?? 0) * fl;
    const c0x = 0.5 - 0.5 * kT + exL, c0y = 0.5 - 0.5 * kL + eyT;
    const c1x = 0.5 + 0.5 * kT + exR, c1y = 0.5 - 0.5 * kR + eyT;
    const c2x = 0.5 - 0.5 * kB + exL, c2y = 0.5 + 0.5 * kL + eyB;
    const c3x = 0.5 + 0.5 * kB + exR, c3y = 0.5 + 0.5 * kR + eyB;
    const u20 = -0.5 * A * (p[10] ?? 0), u21 = -0.5 * A * (p[11] ?? 0);
    const u22 = 0.5 * A * (p[12] ?? 0), u23 = 0.5 * A * (p[13] ?? 0);
    const shx = A * (p[4] ?? 0), shy = A * (p[5] ?? 0);
    return warpPixels(canvas, (u, v) => {
      let pu = u, pv = v, Px = u, Py = v;
      for (let it = 0; it < 6; it++) {
        const t0x = c0x + (c1x - c0x) * pu, t0y = c0y + (c1y - c0y) * pu;
        const b0x = c2x + (c3x - c2x) * pu, b0y = c2y + (c3y - c2y) * pu;
        let qx = t0x + (b0x - t0x) * pv, qy = t0y + (b0y - t0y) * pv;
        let dux = (c1x - c0x) + ((c3x - c2x) - (c1x - c0x)) * pv;
        let duy = (c1y - c0y) + ((c3y - c2y) - (c1y - c0y)) * pv;
        let dvx = b0x - t0x, dvy = b0y - t0y;
        const bu = 4 * pu * (1 - pu), bv = 4 * pv * (1 - pv);
        const kv = u20 + (u21 - u20) * pv;
        const ku = u22 + (u23 - u22) * pu;
        qx += ku * bv; qy += kv * bu;
        dux += (u23 - u22) * bv; duy += kv * (4 - 8 * pu);
        dvx += ku * (4 - 8 * pv); dvy += (u21 - u20) * bu;
        Px = qx + shx * (qy - 0.5);
        Py = qy + shy * (qx - 0.5);
        const j00 = dux + shx * duy, j01 = dvx + shx * dvy;
        const j10 = duy + shy * dux, j11 = dvy + shy * dvx;
        let det = j00 * j11 - j01 * j10;
        if (Math.abs(det) < 1e-6) det = det < 0 ? -1e-6 : 1e-6;
        if (it < 5) {
          const rx = u - Px, ry = v - Py;
          pu += clamp((j11 * rx - j01 * ry) / det, -0.5, 0.5);
          pv += clamp((-j10 * rx + j00 * ry) / det, -0.5, 0.5);
        }
      }
      if (Math.abs(Px - u) > 0.002 || Math.abs(Py - v) > 0.002 || pu < 0 || pu > 1 || pv < 0 || pv > 1)
        return { su: -1, sv: -1 };
      return { su: pu, sv: pv };
    }, true);
  }

  function applyGradient(canvas, fx) {
    const p = fx.params;
    const amount = clamp(p[0] ?? 1, 0, 1);
    const count = Math.round(p[1] ?? 0);
    if (count < 1 || count > 8) return canvas;
    const stride = p.length >= 2 + count * 5 ? 5 : 4;
    const stops = [];
    for (let i = 0; i < count; i++) {
      const base = 2 + i * stride;
      stops.push({ pos: clamp(p[base] ?? 0, 0, 1), r: clamp(p[base + 1] ?? 0, 0, 1), g: clamp(p[base + 2] ?? 0, 0, 1), b: clamp(p[base + 3] ?? 0, 0, 1), a: stride === 5 ? clamp(p[base + 4] ?? 1, 0, 1) : 1 });
    }
    stops.sort((a, b) => a.pos - b.pos);
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        const lum = (0.299 * data[i] + 0.587 * data[i + 1] + 0.114 * data[i + 2]) / 255;
        let a = stops[0], b = stops[stops.length - 1];
        for (let k = 0; k + 1 < stops.length; k++) if (lum >= stops[k].pos && lum <= stops[k + 1].pos) { a = stops[k]; b = stops[k + 1]; break; }
        const t = b.pos > a.pos ? clamp((lum - a.pos) / (b.pos - a.pos), 0, 1) : 0;
        data[i] = data[i] * (1 - amount) + (a.r + (b.r - a.r) * t) * 255 * amount;
        data[i + 1] = data[i + 1] * (1 - amount) + (a.g + (b.g - a.g) * t) * 255 * amount;
        data[i + 2] = data[i + 2] * (1 - amount) + (a.b + (b.b - a.b) * t) * 255 * amount;
      }
    });
  }

  function applyMatrix(canvas, fx) {
    const p = fx.params;
    if (p.length < 9) return canvas;
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        const r = data[i], g = data[i + 1], b = data[i + 2];
        data[i] = clamp(p[0] * r + p[1] * g + p[2] * b + (p[3] || 0) * 255, 0, 255);
        data[i + 1] = clamp(p[4] * r + p[5] * g + p[6] * b + (p[7] || 0) * 255, 0, 255);
        data[i + 2] = clamp(p[8] * r + p[9] * g + p[10] * b + (p[11] || 0) * 255, 0, 255);
      }
    });
  }

  function applyConvolution(canvas, kernel, divisor = 1, bias = 0) {
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    const div = Math.abs(divisor) > 1e-9 ? divisor : 1;
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        for (let c = 0; c < 3; c++) {
          let sum = 0;
          for (let ky = -1; ky <= 1; ky++) {
            for (let kx = -1; kx <= 1; kx++) {
              const px = clamp(x + kx, 0, w - 1), py = clamp(y + ky, 0, h - 1);
              sum += src[(py * w + px) * 4 + c] * kernel[(ky + 1) * 3 + (kx + 1)];
            }
          }
          dst[(y * w + x) * 4 + c] = clamp(sum / div + bias, 0, 255);
        }
        const di = (y * w + x) * 4;
        dst[di + 3] = src[di + 3];
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applyConv(canvas, fx) {
    const p = fx.params;
    if (p.length < 9) return canvas;
    return applyConvolution(canvas, p.slice(0, 9), p[9] || 1, (p[10] || 0) * 255);
  }

  function applyUnsharp(canvas, fx) {
    const amount = clamp(fx.params[0] ?? 1, -2, 4);
    const k = [0, -amount, 0, -amount, 1 + 4 * amount, -amount, 0, -amount, 0];
    return applyConvolution(canvas, k);
  }

  function applyThreshold(canvas, fx) {
    const t = clamp(fx.params[0] ?? 0.5, 0, 1) * 255;
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        const v = (0.299 * data[i] + 0.587 * data[i + 1] + 0.114 * data[i + 2]) >= t ? 255 : 0;
        data[i] = data[i + 1] = data[i + 2] = v;
      }
    });
  }

  function curveLut(count, p, start) {
    const lut = new Uint8ClampedArray(256);
    const pts = [];
    let at = start;
    for (let i = 0; i < count; i++) {
      const x = clamp(p[at] ?? 0, 0, 1);
      const y = clamp(p[at + 1] ?? 0, 0, 1);
      pts.push([x, y]);
      at += 6;
    }
    pts.sort((a, b) => a[0] - b[0]);
    for (let i = 0; i < 256; i++) {
      const x = i / 255;
      let y = x;
      if (pts.length === 1) y = pts[0][1];
      else if (pts.length > 1) {
        if (x <= pts[0][0]) y = pts[0][1];
        else if (x >= pts[pts.length - 1][0]) y = pts[pts.length - 1][1];
        else {
          for (let k = 0; k + 1 < pts.length; k++) {
            if (x >= pts[k][0] && x <= pts[k + 1][0]) {
              const t = (x - pts[k][0]) / Math.max(1e-9, pts[k + 1][0] - pts[k][0]);
              y = pts[k][1] + (pts[k + 1][1] - pts[k][1]) * t;
              break;
            }
          }
        }
      }
      lut[i] = clamp(y * 255, 0, 255);
    }
    return lut;
  }

  function applyCurves(canvas, fx) {
    const p = fx.params;
    if (p.length < 5) return canvas;
    const counts = p.slice(0, 4).map((v) => clamp(Math.round(v), 0, 16));
    const sum = counts.reduce((a, b) => a + b, 0);
    let start = 5;
    if (p.length < 5 + sum * 6) start = 4;
    if (p.length < start + sum * 6) return canvas;
    const luts = counts.map((n, i) => curveLut(n, p, start + counts.slice(0, i).reduce((a, b) => a + b, 0) * 6));
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        data[i] = luts[0][data[i]];
        data[i + 1] = luts[1][data[i + 1]];
        data[i + 2] = luts[2][data[i + 2]];
        if (counts[3] > 0) {
          data[i] = luts[3][data[i]];
          data[i + 1] = luts[3][data[i + 1]];
          data[i + 2] = luts[3][data[i + 2]];
        }
      }
    });
  }

  function applyCookie(canvas, fx) {
    const p = fx.params;
    if (p.length < 9) return canvas;
    const shape = Math.round(p[0] ?? 0);
    const size = clamp(p[2] ?? 0.5, 0.01, 2);
    const feather = clamp(p[3] ?? 0, 0, 1);
    const cx = clamp(p[7] ?? 0.5, 0, 1) * canvas.width;
    const cy = (1 - clamp(p[8] ?? 0.5, 0, 1)) * canvas.height;
    const rx = size * canvas.width * 0.5, ry = size * canvas.height * 0.5;
    const mask = makeCanvas(canvas.width, canvas.height);
    const mctx = mask.getContext("2d");
    mctx.fillStyle = "#fff";
    const sigma = feather * Math.min(canvas.width, canvas.height) * 0.12;
    if (sigma > 0.2) mctx.filter = `blur(${sigma}px)`;
    mctx.beginPath();
    if (shape === 3) mctx.rect(cx - rx, cy - ry, rx * 2, ry * 2);
    else if (shape === 4) {
      mctx.moveTo(cx, cy - ry); mctx.lineTo(cx + rx, cy); mctx.lineTo(cx, cy + ry); mctx.lineTo(cx - rx, cy); mctx.closePath();
    } else if (shape === 5) {
      const r = Math.min(rx, ry); mctx.rect(cx - r, cy - r, r * 2, r * 2);
    } else if (shape === 6) {
      mctx.moveTo(cx, cy - ry); mctx.lineTo(cx + rx, cy + ry); mctx.lineTo(cx - rx, cy + ry); mctx.closePath();
    } else {
      mctx.ellipse(cx, cy, shape === 2 ? rx * 0.65 : rx, shape === 2 ? ry : ry * 0.65, 0, 0, Math.PI * 2);
    }
    mctx.fill();
    const out = makeCanvas(canvas.width, canvas.height);
    const octx = out.getContext("2d");
    octx.drawImage(canvas, 0, 0);
    octx.globalCompositeOperation = "destination-in";
    octx.drawImage(mask, 0, 0);
    return out;
  }

  function applyBump(canvas, fx) {
    const p = fx.params;
    const amount = clamp(p[1] ?? 0.5, 0, 2);
    const ambience = clamp(p[3] ?? 0.1, 0, 1);
    const height = clamp(p[5] ?? 0.5, -2, 2);
    const lx = (p[8] ?? -1) || -1, ly = (p[9] ?? -1) || -1;
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    const lum = (x, y) => {
      const xx = clamp(x, 0, w - 1), yy = clamp(y, 0, h - 1), i = (yy * w + xx) * 4;
      return (0.299 * src[i] + 0.587 * src[i + 1] + 0.114 * src[i + 2]) / 255;
    };
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const dx = lum(x + 1, y) - lum(x - 1, y);
        const dy = lum(x, y + 1) - lum(x, y - 1);
        const sh = clamp(ambience + amount * height * (dx * lx + dy * ly) * 1.8, 0, 2);
        const i = (y * w + x) * 4;
        dst[i] = clamp(src[i] * sh, 0, 255);
        dst[i + 1] = clamp(src[i + 1] * sh, 0, 255);
        dst[i + 2] = clamp(src[i + 2] * sh, 0, 255);
        dst[i + 3] = src[i + 3];
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applyFlare(canvas, fx) {
    const p = fx.params;
    const color = [clamp(p[0] ?? 1, 0, 1) * 255, clamp(p[1] ?? 1, 0, 1) * 255, clamp(p[2] ?? 1, 0, 1) * 255];
    const cx = clamp(p[3] ?? 0.5, 0, 1) * canvas.width;
    const cy = (1 - clamp(p[4] ?? 0.5, -2, 2)) * canvas.height;
    const radius = clamp(p[9] ?? 0.5, 0.02, 2) * Math.min(canvas.width, canvas.height) * 0.7;
    const strength = clamp(p[7] ?? 0.5, 0, 1);
    const out = makeCanvas(canvas.width, canvas.height);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    const g = ctx.createRadialGradient(cx, cy, 0, cx, cy, radius * 2.5);
    g.addColorStop(0, `rgba(${color[0]},${color[1]},${color[2]},${strength})`);
    g.addColorStop(0.15, `rgba(${color[0]},${color[1]},${color[2]},${strength * 0.4})`);
    g.addColorStop(1, "rgba(0,0,0,0)");
    ctx.globalCompositeOperation = "screen";
    ctx.fillStyle = g;
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    return out;
  }

  function applyLightRays(canvas, fx) {
    const p = fx.params;
    const cx = clamp(p[0] ?? 0.5, 0, 1) * canvas.width;
    const cy = (1 - clamp(p[1] ?? 0.5, 0, 1)) * canvas.height;
    const strength = clamp(p[6] ?? 0.5, 0, 1);
    if (strength <= 0) return canvas;
    const out = makeCanvas(canvas.width, canvas.height);
    const ctx = out.getContext("2d");
    ctx.drawImage(canvas, 0, 0);
    const rad = Math.hypot(canvas.width, canvas.height) * 0.7;
    const g = ctx.createRadialGradient(cx, cy, 0, cx, cy, rad);
    g.addColorStop(0, `rgba(${clamp(p[2]??1,0,1)*255},${clamp(p[3]??1,0,1)*255},${clamp(p[4]??1,0,1)*255},${strength * 0.8})`);
    g.addColorStop(1, "rgba(0,0,0,0)");
    ctx.globalCompositeOperation = "screen";
    ctx.fillStyle = g;
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    return out;
  }

  function applyRadialBlur(canvas, fx) {
    const amount = clamp(fx.params[0] ?? 0.1, 0, 1);
    if (amount <= 0.001) return canvas;
    const p = fx.params;
    const cx = (p[1] ?? 0.5) * canvas.width, cy = (p[2] ?? 0.5) * canvas.height;
    const w = canvas.width, h = canvas.height;
    const src = getPixels(canvas).data;
    const out = makeCanvas(w, h);
    const octx = out.getContext("2d");
    const img = octx.createImageData(w, h);
    const dst = img.data;
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        let r = 0, g = 0, b = 0, a = 0;
        for (let k = -8; k <= 8; k++) {
          const f = 1 + k * amount * 0.12;
          const sx = clamp(Math.round(cx + (x - cx) * f), 0, w - 1);
          const sy = clamp(Math.round(cy + (y - cy) * f), 0, h - 1);
          const si = (sy * w + sx) * 4;
          r += src[si]; g += src[si + 1]; b += src[si + 2]; a += src[si + 3];
        }
        const di = (y * w + x) * 4;
        dst[di] = r / 17; dst[di + 1] = g / 17; dst[di + 2] = b / 17; dst[di + 3] = a / 17;
      }
    }
    octx.putImageData(img, 0, 0);
    return out;
  }

  function applyLab(canvas, fx) {
    const p = fx.params;
    const light = p[0] ?? 1, a = p[1] ?? 0, b = p[2] ?? 0;
    const invert = (p[3] ?? 0) !== 0, desat = (p[4] ?? 0) !== 0;
    return pixelMap(canvas, (data) => {
      for (let i = 0; i < data.length; i += 4) {
        if (invert) { data[i] = 255 - data[i]; data[i + 1] = 255 - data[i + 1]; data[i + 2] = 255 - data[i + 2]; }
        const y = 0.299 * data[i] + 0.587 * data[i + 1] + 0.114 * data[i + 2];
        let r = (desat ? y : data[i]) * light + a * 80;
        let g = (desat ? y : data[i + 1]) * light;
        let bb = (desat ? y : data[i + 2]) * light + b * 80;
        data[i] = clamp(r, 0, 255); data[i + 1] = clamp(g, 0, 255); data[i + 2] = clamp(bb, 0, 255);
      }
    });
  }

  function applySwirlDeg(canvas, fx) {
    const deg = fx.params[0] ?? 0;
    const scale = Math.max(Math.abs(fx.params[1] ?? 1), 0.01);
    const cx = 0.5, cy = 0.5, sx = 0.5 * scale, sy = 0.5 * scale;
    return warpPixels(canvas, (u, v) => {
      const dx = (u - cx) / sx, dy = (v - cy) / sy;
      const rr = Math.sqrt(dx * dx + dy * dy);
      const ff = clamp(1 - rr, 0, 1);
      const th = -deg * Math.PI / 180 * ff * ff;
      const cs = Math.cos(th), sn = Math.sin(th);
      return { su: cx + (cs * dx - sn * dy) * sx, sv: cy + (sn * dx + cs * dy) * sy };
    });
  }

  function applyShadow3d(canvas, fx) {
    const w = canvas.width, h = canvas.height;
    const scale = clamp(fx.params[0] ?? 0.86, 0.4, 0.98);
    const cw = Math.max(4, Math.round(w * scale));
    const ch = Math.max(4, Math.round(h * scale));
    const card = makeCanvas(cw, ch);
    card.getContext("2d").drawImage(canvas, 0, 0, cw, ch);
    const shadow = makeCanvas(cw, ch);
    const sctx = shadow.getContext("2d");
    sctx.drawImage(card, 0, 0);
    sctx.globalCompositeOperation = "source-in";
    sctx.fillStyle = "#000";
    sctx.fillRect(0, 0, cw, ch);
    const out = makeCanvas(w, h);
    const ctx = out.getContext("2d");
    const mx = (w - cw) / 2, my = (h - ch) / 2;
    const dx = clamp(fx.params[1] ?? 2, 0, 20) * w / 100;
    const dy = clamp(fx.params[2] ?? 3, 0, 20) * h / 100;
    const step = clamp(fx.params[3] ?? 1, 0, 20) * Math.min(w, h) / 100;
    const layers = Math.round(clamp(fx.params[4] ?? 4, 1, 6));
    const blur = clamp(fx.params[5] ?? 0.5, 0, 5) * Math.min(w, h) / 100;
    const opacity = clamp(fx.params[6] ?? 0.6, 0, 1);
    for (let i = layers - 1; i >= 0; i--) {
      const ox = clamp(Math.round(mx + dx + i * step), 0, w - cw);
      const oy = clamp(Math.round(my + dy + i * step), 0, h - ch);
      ctx.save();
      ctx.globalAlpha = opacity;
      if (blur > 0.05) ctx.filter = `blur(${blur}px)`;
      ctx.drawImage(shadow, ox, oy);
      ctx.restore();
    }
    ctx.drawImage(card, Math.round(mx), Math.round(my));
    return out;
  }

  function applyFx(canvas, fx, time) {
    switch (fx.name) {
      case "levels": return applyLevels(canvas, fx);
      case "duochrome": return applyDuochrome(canvas, fx);
      case "chromakey": case "chromakeyer": return applyChroma(canvas, fx);
      case "fisheye": return warpFisheye(canvas, fx);
      case "linedraw": case "linedrawing": return applyLineDraw(canvas, fx);
      case "pixelate": return applyPixelate(canvas, fx);
      case "radialpixelate": case "radial_pixelate": case "vradialpixelate": return applyRadialPixelate(canvas, fx);
      case "mirror": return applyMirror(canvas, fx);
      case "aeghost": return applyBlurComposite(canvas, (fx.params[1] ?? 0.03) * canvas.width * 0.55, fx.params[0] ?? 0.6);
      case "glowpro": case "glow": return applyBlurComposite(canvas, (fx.params[0] ?? 0.1) * canvas.width * 0.75, fx.params[1] ?? 0.7);
      case "wiggle": return applyWiggle(canvas, fx, time);
      case "vignette": return applyVignette(canvas, fx);
      case "border": case "vegasborder": return applyBorder(canvas, fx);
      case "film": return applyFilm(canvas, fx, time);
      case "tv": return applyTV(canvas, fx, time);
      case "3dshadow": case "shadow3d": case "roomshadow": return applyShadow3d(canvas, fx);
      case "linearblur": case "linearblur8": return applyLinearBlur(canvas, fx);
      case "vswirl": case "swirl": return applySwirl(canvas, fx);
      case "swirl2": return applySwirlDeg(canvas, fx);
      case "vpinch": case "pinch": case "spherize": return applyPinch(canvas, fx);
      case "vwave": case "wave": return applyWave(canvas, fx);
      case "deform": return applyDeform(canvas, fx);
      case "gradient": case "gradmap": return applyGradient(canvas, fx);
      case "matrix": case "colorcorrector": return applyMatrix(canvas, fx);
      case "conv": return applyConv(canvas, fx);
      case "unsharp": return applyUnsharp(canvas, fx);
      case "threshold": return applyThreshold(canvas, fx);
      case "curves": case "colorcurves": return applyCurves(canvas, fx);
      case "cookie": case "cookiecutter": return applyCookie(canvas, fx);
      case "bumpmap": return applyBump(canvas, fx);
      case "lensflare": case "flare": return applyFlare(canvas, fx);
      case "lightrays": return applyLightRays(canvas, fx);
      case "radialblur": return applyRadialBlur(canvas, fx);
      case "lab": case "labadjust": return applyLab(canvas, fx);
      case "badsync": case "tvlook": return applyTV(canvas, fx, time);
      case "shake": return applyWiggle(canvas, { params: [clamp((fx.params[0] ?? 12) * 2, 0, 100), fx.params[1] ?? 9, 0.6] }, time);
      default: return canvas;
    }
  }

  function drawTextClip(ctx, clip) {
    const p = state.project;
    const w = ctx.canvas.width, h = ctx.canvas.height;
    const scale = w / p.width;
    const size = Number.parseFloat(clip.opts.size ?? 48) * scale;
    const color = clip.opts.color || clip.color || "#f3efe6";
    const hasX = clip.opts.x !== undefined;
    const hasY = clip.opts.y !== undefined;
    const ax = String(clip.opts.align || (hasX ? "left" : "center")).toLowerCase();
    const ay = String(clip.opts.valign || (hasY ? "top" : "middle")).toLowerCase();
    const x = hasX ? Number.parseFloat(clip.opts.x) * scale :
      ax === "left" ? 0 : ax === "right" ? w : w / 2;
    const y = hasY ? Number.parseFloat(clip.opts.y) * scale :
      ay === "top" ? 0 : ay === "bottom" ? h : h / 2;
    ctx.save();
    ctx.fillStyle = color;
    ctx.textAlign = ax === "left" ? "left" : ax === "right" ? "right" : "center";
    ctx.textBaseline = ay === "top" ? "top" : ay === "bottom" ? "bottom" : "middle";
    ctx.font = `600 ${Math.max(10, size)}px "Space Grotesk", sans-serif`;
    const lines = String(clip.text || clip.name || "").split("\\n");
    const lh = size * 1.15;
    const startY = ay === "bottom" ? y - (lines.length - 1) * lh : y;
    lines.forEach((line, i) => ctx.fillText(line, x, startY + i * lh));
    ctx.restore();
  }

  function drawClipLayer(clip, time) {
    const w = labCanvas.width, h = labCanvas.height;
    const layer = makeCanvas(w, h);
    const ctx = layer.getContext("2d", { willReadFrequently: true });
    const filter = buildFilter(clip.fx);
    if (clip.type === "color") {
      ctx.fillStyle = clip.color || "#ff7a18";
      ctx.fillRect(0, 0, w, h);
    } else if (clip.type === "text") {
      drawTextClip(ctx, clip);
    } else {
      drawSourceInto(ctx, clip, time, filter);
    }
    let result = layer;
    for (const fx of clip.fx) {
      result = applyFx(result, fx, time);
    }
    return result;
  }

  function activeMediaClip(time) {
    if (!state.project) return null;
    let audio = null;
    for (const clip of state.project.clips) {
      if (time < clip.start - 1e-6 || time >= clip.start + clip.length - 1e-6) continue;
      if (clip.type === "video") return clip;
      if (clip.type === "audio" && !audio) audio = clip;
    }
    return audio;
  }

  function sourceTimeFor(time) {
    const clip = activeMediaClip(time);
    if (!clip) return null;
    const inSec = Number.parseFloat(clip.opts.in ?? 0) || 0;
    const speed = clamp(Number.parseFloat(clip.opts.speed ?? 1) || 1, 0.1, 4);
    const el = previewAudioElement();
    const duration = el && Number.isFinite(el.duration) ? el.duration : 0;
    let target = inSec + Math.max(0, time - clip.start) * speed;
    if (duration > 0) target = ((target % duration) + duration) % duration;
    return { clip, time: target, speed };
  }

  function audioClipAt(time) {
    if (!state.project) return null;
    for (const clip of state.project.clips) {
      if (clip.type !== "audio") continue;
      if (time < clip.start - 1e-6 || time >= clip.start + clip.length - 1e-6) continue;
      let vol = Number.parseFloat(clip.opts.vol ?? 1);
      if (!Number.isFinite(vol)) vol = 1;
      const local = time - clip.start;
      const fin = Number.parseFloat(clip.opts.fadein ?? 0);
      const fout = Number.parseFloat(clip.opts.fadeout ?? 0);
      if (Number.isFinite(fin) && fin > 0 && local < fin) vol *= clamp(local / fin, 0, 1);
      if (Number.isFinite(fout) && fout > 0 && local > clip.length - fout) vol *= clamp((clip.length - local) / fout, 0, 1);
      return { clip, volume: clamp(vol, 0, 1) };
    }
    return null;
  }

  function stageAudioBadge() {
    const badge = $("#lab-stage-badge");
    if (!badge) return;
    badge.textContent = source.audioAvailable ? "PREVIEW + AUDIO" : "PREVIEW";
  }

  function updateVolumeUI() {
    const slider = $("#lab-volume");
    const button = $("#lab-mute");
    const wrap = button?.closest(".volume-control");
    if (slider) slider.value = String(state.volume);
    if (wrap) wrap.classList.toggle("is-muted", state.muted || state.volume <= 0.001);
    if (button) {
      const label = state.muted || state.volume <= 0.001 ? "Unmute preview audio" : "Mute preview audio";
      button.setAttribute("aria-label", label);
      button.title = label;
    }
  }

  function previewAudioElement() {
    if (source.video) return source.video;
    if (source.audio) return source.audio;
    if (source.kind === "demo") return source.demoAudio;
    return null;
  }

  function syncPreviewAudio(time) {
    const el = previewAudioElement();
    if (!el) return;
    const info = sourceTimeFor(time);
    if (info) {
      try { el.playbackRate = info.speed; } catch { /* ignore */ }
    }
    const hasAudioLines = Boolean(state.project?.clips.some((c) => c.type === "audio"));
    const active = audioClipAt(time);
    let factor = active ? active.volume : hasAudioLines ? 0 : 1;
    const target = state.muted ? 0 : clamp(state.volume * factor, 0, 1);
    if (Math.abs((el.volume ?? 1) - target) > 0.004) el.volume = target;
    el.muted = target <= 0.002;
    if (state.playing) {
      if (el.paused) el.play().catch(() => {});
    } else if (!el.paused) {
      el.pause();
    }
  }

  function seekPreviewAudio(time, force = false) {
    const el = previewAudioElement();
    if (!el || !Number.isFinite(el.duration) || el.duration <= 0) return;
    const info = sourceTimeFor(time);
    const target = info ? info.time : 0;
    if (force || Math.abs(el.currentTime - target) > 0.35) {
      try { el.currentTime = Math.min(target, Math.max(0, el.duration - 0.04)); } catch { /* not seekable yet */ }
    }
  }

  function drawFrame(time) {
    if (!state.project || !labCtx) return;
    const p = state.project;
    const w = labCanvas.width, h = labCanvas.height;
    labCtx.clearRect(0, 0, w, h);
    labCtx.fillStyle = "#050608";
    labCtx.fillRect(0, 0, w, h);

    const active = p.clips.filter((c) => c.type !== "audio" && time >= c.start - 1e-6 && time < c.start + c.length - 1e-6);
    for (const clip of active) {
      const local = time - clip.start;
      let alpha = clamp(Number.parseFloat(clip.opts.opacity ?? 1), 0, 1);
      const fin = Number.parseFloat(clip.opts.fadein ?? 0);
      const fout = Number.parseFloat(clip.opts.fadeout ?? 0);
      if (fin > 0 && local < fin) alpha *= clamp(local / fin, 0, 1);
      if (fout > 0 && local > clip.length - fout) alpha *= clamp((clip.length - local) / fout, 0, 1);
      if (alpha <= 0) continue;
      const layer = drawClipLayer(clip, time);
      labCtx.save();
      labCtx.globalAlpha = alpha;
      const blend = String(clip.opts.blend || "").toLowerCase();
      labCtx.globalCompositeOperation = blend === "addition" ? "lighter" :
        blend === "multiply" ? "multiply" :
        blend === "screen" ? "screen" :
        blend === "overlay" ? "overlay" : "source-over";
      labCtx.drawImage(layer, 0, 0);
      labCtx.restore();
    }
    // project-wide output fx
    if (p.outputfx.length) {
      const base = makeCanvas(w, h);
      base.getContext("2d").drawImage(labCanvas, 0, 0);
      let result = base;
      for (const fx of p.outputfx) result = applyFx(result, fx, time);
      labCtx.clearRect(0, 0, w, h);
      labCtx.drawImage(result, 0, 0);
    }
    syncPreviewAudio(time);
  }

  function updateLabTransport() {
    if (!state.project) return;
    const p = state.project;
    if (labRange) labRange.value = String(clamp(state.time, 0, p.length));
    if (labTime) labTime.textContent = `${fmtTime(state.time, 2)} / ${fmtTime(p.length, 2)}`;
    const ph = labPlayhead();
    if (ph) ph.style.left = `${(clamp(state.time, 0, p.length) / p.length) * 100}%`;
    labPlay?.classList.toggle("is-playing", state.playing);
  }

  function logRender(message, level = "") {
    if (!renderLogEl) return;
    const now = new Date();
    const stamp = now.toLocaleTimeString([], { hour12: false, hour: "2-digit", minute: "2-digit", second: "2-digit" });
    const line = document.createElement("span");
    if (level) line.className = `log-${level}`;
    line.textContent = `[${stamp}] ${message}\n`;
    renderLogEl.appendChild(line);
    while (renderLogEl.childNodes.length > 260) renderLogEl.removeChild(renderLogEl.firstChild);
    renderLogEl.scrollTop = renderLogEl.scrollHeight;
  }

  function setRenderStatus(text) {
    if (renderStatusEl) renderStatusEl.textContent = text;
  }

  function setRenderProgress(pct) {
    if (renderProgressEl) renderProgressEl.style.width = `${clamp(pct, 0, 100)}%`;
  }

  function pickRecordMime() {
    if (!window.MediaRecorder) return null;
    const types = [
      "video/mp4;codecs=avc1.42E01E,mp4a.40.2",
      "video/mp4",
      "video/webm;codecs=vp8,opus",
      "video/webm;codecs=vp9,opus",
      "video/webm"
    ];
    for (const type of types) {
      if (!MediaRecorder.isTypeSupported || MediaRecorder.isTypeSupported(type)) return type;
    }
    return "";
  }

  function renderExtension(mime) {
    return mime.includes("mp4") ? "mp4" : "webm";
  }

  function releaseRecordUrl() {
    if (recordUrl) {
      URL.revokeObjectURL(recordUrl);
      recordUrl = null;
    }
  }

  async function addAudioToStream(stream) {
    const el = previewAudioElement();
    if (!el) {
      logRender("no audio source attached; rendering video only", "warn");
      return false;
    }
    try {
      const capture = el.captureStream || el.mozCaptureStream;
      if (capture) {
        const mediaStream = capture.call(el);
        const tracks = mediaStream.getAudioTracks();
        if (tracks.length) {
          tracks.forEach((track) => stream.addTrack(track));
          logRender(`audio track captured from ${source.kind} media`, "ok");
          return true;
        }
      }
    } catch (err) {
      logRender(`media audio capture failed: ${err.message}`, "warn");
    }
    try {
      if (!audioContext) audioContext = new (window.AudioContext || window.webkitAudioContext)();
      await audioContext.resume();
      let destination = audioDestinations.get(el);
      if (!destination) {
        const sourceNode = audioContext.createMediaElementSource(el);
        destination = audioContext.createMediaStreamDestination();
        sourceNode.connect(destination);
        sourceNode.connect(audioContext.destination);
        audioDestinations.set(el, destination);
        logRender("audio routed through WebAudio capture", "ok");
      }
      destination.stream.getAudioTracks().forEach((track) => stream.addTrack(track));
      return true;
    } catch (err) {
      logRender(`audio unavailable: ${err.message}`, "warn");
      return false;
    }
  }

  function finalizeRender() {
    if (mediaRecorder) mediaRecorder = null;
    const blob = new Blob(recordChunks, { type: recordMime || "video/webm" });
    recordChunks = [];
    if (!blob.size) {
      setRenderStatus("failed");
      logRender("render finished with no data", "err");
      labRender.disabled = false;
      labStopRender.hidden = true;
      return;
    }
    releaseRecordUrl();
    recordUrl = URL.createObjectURL(blob);
    const ext = renderExtension(recordMime);
    if (labDownloadVideo) {
      labDownloadVideo.href = recordUrl;
      labDownloadVideo.download = `tved-preview.${ext}`;
      labDownloadVideo.textContent = `Download .${ext}`;
      labDownloadVideo.hidden = false;
    }
    setRenderStatus("done");
    setRenderProgress(100);
    logRender(`render complete: ${(blob.size / 1024 / 1024).toFixed(2)} MB .${ext}`, "ok");
    if (state.project?.length) {
      state.time = Math.max(0, state.project.length - 1 / (state.project.fps || 30));
      state.lastDrawnTime = -1;
      state.dirty = true;
    }
    labRender.disabled = false;
    labStopRender.hidden = true;
  }

  function finishRender(cancelled = false) {
    if (!state.rendering) return;
    state.rendering = false;
    recordCancelled = cancelled;
    state.playing = false;
    state.dirty = true;
    syncPreviewAudio(state.time);
    updateLabTransport();
    setRenderStatus(cancelled ? "stopped" : "finishing");
    logRender(cancelled ? "render stopped by user; finalizing partial file" : "finalizing encoder", "warn");
    labRender.disabled = false;
    labStopRender.hidden = true;
    if (mediaRecorder && mediaRecorder.state !== "inactive") {
      window.setTimeout(() => {
        try { if (mediaRecorder && mediaRecorder.state !== "inactive") mediaRecorder.stop(); } catch (err) {
          logRender(`encoder stop failed: ${err.message}`, "err");
        }
      }, cancelled ? 0 : 140);
    }
  }

  async function startRender() {
    if (state.rendering) return;
    if (!state.project) {
      logRender("no project loaded", "err");
      return;
    }
    if (!window.MediaRecorder) {
      setRenderStatus("unsupported");
      logRender("MediaRecorder is not available in this browser", "err");
      return;
    }
    const mime = pickRecordMime();
    if (mime === null) {
      setRenderStatus("unsupported");
      logRender("this browser cannot record video from a canvas", "err");
      return;
    }
    // Prime audio while the click is still a user gesture (important in Firefox).
    try {
      if (!audioContext) audioContext = new (window.AudioContext || window.webkitAudioContext)();
      await audioContext.resume();
    } catch { /* optional */ }
    releaseRecordUrl();
    if (labDownloadVideo) labDownloadVideo.hidden = true;
    recordChunks = [];
    recordMime = mime;
    recordCancelled = false;
    renderLogEl.textContent = "";
    setRenderProgress(0);
    setRenderStatus("starting");
    logRender(`requested ${labCanvas.width}x${labCanvas.height} @ ${state.project.fps} fps`);
    state.playing = false;
    state.time = 0;
    state.lastDrawnTime = -1;
    state.activeClipIdx = -1;
    state.dirty = true;
    seekPreviewAudio(0, true);
    syncPreviewAudio(0);
    drawFrame(0);
    updateLabTransport();

    let stream = null;
    try {
      const capture = labCanvas.captureStream || labCanvas.mozCaptureStream;
      stream = capture ? capture.call(labCanvas, state.project.fps) : null;
    } catch (err) {
      logRender(`canvas capture failed: ${err.message}`, "err");
    }
    if (!stream) {
      setRenderStatus("failed");
      logRender("canvas captureStream is not available", "err");
      return;
    }
    const hasAudio = await addAudioToStream(stream);
    const fps = state.project.fps || 30;
    const bitrate = Math.min(8000000, Math.max(2500000, Math.round(labCanvas.width * labCanvas.height * fps * 0.35)));
    const options = {
      mimeType: mime || undefined,
      videoBitsPerSecond: bitrate,
      audioBitsPerSecond: 128000
    };
    try {
      mediaRecorder = new MediaRecorder(stream, options);
    } catch (err) {
      try {
        mediaRecorder = new MediaRecorder(stream);
        logRender("using browser default encoder options", "warn");
      } catch (err2) {
        setRenderStatus("failed");
        logRender(`MediaRecorder failed: ${err2.message}`, "err");
        return;
      }
    }
    mediaRecorder.ondataavailable = (event) => {
      if (event.data && event.data.size) recordChunks.push(event.data);
    };
    mediaRecorder.onerror = (event) => {
      logRender(`encoder error: ${event.error?.message || "unknown"}`, "err");
    };
    mediaRecorder.onstop = finalizeRender;

    state.rendering = true;
    state.playing = true;
    state.lastTs = 0;
    state.lastDrawnTime = -1;
    state.lastRenderLog = 0;
    state.dirty = true;
    labRender.disabled = true;
    labStopRender.hidden = false;
    mediaRecorder.start(250);
    setRenderStatus("rendering");
    logRender(`encoding ${mime || "browser default"}${hasAudio ? " + audio" : ""} at ${bitrate / 1000000} Mbps`, "ok");
    logRender("keep this tab visible while the browser records", "warn");
    syncPreviewAudio(0);
  }

  function labLoop(ts) {
    if (!state.project) {
      requestAnimationFrame(labLoop);
      return;
    }
    if (!state.lastTs) state.lastTs = ts;
    const dt = Math.min(0.2, (ts - state.lastTs) / 1000);
    state.lastTs = ts;
    if (state.playing) {
      state.time += dt;
      if (state.time >= state.project.length) {
        if (state.rendering) {
          state.time = state.project.length;
          state.playing = false;
          state.dirty = true;
          setRenderProgress(100);
          setRenderStatus("finishing");
          logRender("timeline end reached; finalizing video", "ok");
          window.setTimeout(() => finishRender(false), 140);
        } else {
          state.time = 0;
          seekPreviewAudio(0);
        }
      }
      if (state.rendering) {
        const pct = clamp(state.time / state.project.length, 0, 1) * 100;
        setRenderProgress(pct);
        const now = performance.now();
        if (now - state.lastRenderLog > 1000) {
          logRender(`encoding ${pct.toFixed(0)}% (${fmtTime(state.time, 1)} / ${fmtTime(state.project.length, 1)})`);
          state.lastRenderLog = now;
        }
      }
    }
    const mediaInfo = sourceTimeFor(state.time);
    if (mediaInfo && mediaInfo.clip.idx !== state.activeClipIdx) {
      state.activeClipIdx = mediaInfo.clip.idx;
      seekPreviewAudio(state.time, true);
    }
    const fps = state.project.fps || 30;
    const frameDue = state.lastDrawnTime < 0 || state.time - state.lastDrawnTime >= (1 / fps) * 0.85;
    if (state.dirty || (state.playing && frameDue)) {
      drawFrame(state.time);
      state.lastDrawnTime = state.time;
      updateLabTransport();
      state.dirty = false;
    }
    requestAnimationFrame(labLoop);
  }

  function clearAVMedia() {
    if (source.demoAudio) {
      source.demoAudio.pause();
      source.demoAudio.currentTime = 0;
    }
    if (source.video) {
      source.video.pause();
      source.video.removeAttribute("src");
      source.video.load();
      source.video.remove();
      source.video = null;
    }
    if (source.audio) {
      source.audio.pause();
      source.audio.removeAttribute("src");
      source.audio.load();
      source.audio.remove();
      source.audio = null;
    }
    if (source.avUrl) {
      URL.revokeObjectURL(source.avUrl);
      source.avUrl = null;
    }
    source.audioAvailable = false;
    stageAudioBadge();
  }

  function loadDemoImage() {
    if (source.imageUrl) {
      URL.revokeObjectURL(source.imageUrl);
      source.imageUrl = null;
    }
    source.image = null;
    source.kind = "demo";
    source.ready = false;
    const img = new Image();
    img.src = "assets/demo-source.jpg";
    img.onload = () => {
      source.image = img;
      source.ready = true;
      state.dirty = true;
      stageAudioBadge();
    };
    img.onerror = () => {
      source.image = null;
      source.ready = false;
      state.dirty = true;
    };
  }

  function loadDemoMedia() {
    clearAVMedia();
    loadDemoImage();
    if (source.demoAudio) {
      source.demoAudio.currentTime = 0;
      source.audioAvailable = true;
      stageAudioBadge();
    }
    updateVolumeUI();
    state.time = 0;
    state.lastDrawnTime = -1;
    state.activeClipIdx = -1;
    state.dirty = true;
  }

  async function loadTvedProjectFile(file) {
    if (!file) return;
    if (state.rendering) {
      logRender("stop the render before loading another project", "warn");
      return;
    }
    try {
      const text = await file.text();
      labSource.value = text;
      updateLineNumbers();
      $$(".chip[data-preset]").forEach((chip) => chip.classList.remove("is-active"));
      const ok = setProjectFromText(text, { resetTime: true });
      state.time = 0;
      state.playing = false;
      state.lastTs = 0;
      state.lastDrawnTime = -1;
      state.activeClipIdx = -1;
      state.dirty = true;
      setRenderStatus("ready");
      setRenderProgress(0);
      updateLabTransport();
      logRender(`loaded project file: ${file.name}`, "ok");
      if (ok && state.project?.media.size) labStatus.textContent = "project loaded · load its media to preview";
    } catch (err) {
      logRender(`could not load ${file.name}: ${err.message}`, "err");
    }
  }

  function loadMediaFile(file) {
    if (!file) return;
    if (state.rendering) { logRender("stop the render before loading new media", "warn"); return; }
    const type = file.type || "";
    state.time = 0;
    state.playing = false;
    state.lastTs = 0;
    state.lastDrawnTime = -1;
    state.activeClipIdx = -1;
    state.dirty = true;
    updateLabTransport();

    if (type.startsWith("image/")) {
      clearAVMedia();
      if (source.imageUrl) URL.revokeObjectURL(source.imageUrl);
      source.imageUrl = URL.createObjectURL(file);
      const img = new Image();
      img.src = source.imageUrl;
      img.onload = () => {
        source.image = img;
        source.kind = "image";
        source.ready = true;
        source.audioAvailable = false;
        stageAudioBadge();
        updateVolumeUI();
        state.dirty = true;
      };
      img.onerror = () => {
        source.ready = false;
        state.dirty = true;
      };
      updateLabTransport();
      return;
    }

    if (!type.startsWith("video/") && !type.startsWith("audio/")) return;

    clearAVMedia();
    if (!source.image) loadDemoImage();
    source.avUrl = URL.createObjectURL(file);

    if (type.startsWith("video/")) {
      const video = document.createElement("video");
      video.src = source.avUrl;
      video.loop = false;
      video.playsInline = true;
      video.preload = "auto";
      mediaPool.appendChild(video);
      video.volume = state.muted ? 0 : state.volume;
      video.muted = state.muted;
      video.addEventListener("loadeddata", () => {
        source.video = video;
        source.kind = "video";
        source.ready = true;
        source.audioAvailable = true;
        stageAudioBadge();
        updateVolumeUI();
        fitProjectToMediaDuration(video.duration);
        state.dirty = true;
        seekPreviewAudio(state.time);
        syncPreviewAudio(state.time);
      }, { once: true });
      video.addEventListener("error", () => {
        source.audioAvailable = false;
        stageAudioBadge();
        state.dirty = true;
      });
      video.addEventListener("ended", () => {
        if (!state.playing) return;
        try { video.currentTime = 0; video.play().catch(() => {}); } catch { /* ignore */ }
      });
    } else {
      const audio = new Audio();
      audio.src = source.avUrl;
      audio.loop = false;
      audio.preload = "auto";
      mediaPool.appendChild(audio);
      audio.volume = state.muted ? 0 : state.volume;
      audio.muted = state.muted;
      audio.addEventListener("loadeddata", () => {
        source.audio = audio;
        source.kind = "audio";
        source.ready = true;
        source.audioAvailable = true;
        stageAudioBadge();
        updateVolumeUI();
        fitProjectToMediaDuration(audio.duration);
        state.dirty = true;
        seekPreviewAudio(state.time);
        syncPreviewAudio(state.time);
      }, { once: true });
      audio.addEventListener("error", () => {
        source.audioAvailable = false;
        stageAudioBadge();
        state.dirty = true;
      });
      audio.addEventListener("ended", () => {
        if (!state.playing) return;
        try { audio.currentTime = 0; audio.play().catch(() => {}); } catch { /* ignore */ }
      });
    }
    updateLabTransport();
  }

  function applyPreset(name) {
    if (state.rendering) return;
    const text = PRESETS[name];
    if (!text || !labSource) return;
    labSource.value = text;
    $$(".chip[data-preset]").forEach((chip) => chip.classList.toggle("is-active", chip.dataset.preset === name));
    updateLineNumbers();
    setProjectFromText(text, { resetTime: true });
    state.time = 0;
    state.lastDrawnTime = -1;
    state.dirty = true;
  }

  labSource?.addEventListener("input", () => {
    updateLineNumbers();
    setProjectFromText(labSource.value, { resetTime: false });
    state.dirty = true;
  });
  labSource?.addEventListener("scroll", () => {
    if (labLines) labLines.scrollTop = labSource.scrollTop;
  });
  labSource?.addEventListener("keydown", (event) => {
    if (event.key !== "Tab") return;
    event.preventDefault();
    const start = labSource.selectionStart;
    const end = labSource.selectionEnd;
    labSource.value = `${labSource.value.slice(0, start)}  ${labSource.value.slice(end)}`;
    labSource.selectionStart = labSource.selectionEnd = start + 2;
    labSource.dispatchEvent(new Event("input"));
  });

  $("#lab-run")?.addEventListener("click", () => {
    if (!setProjectFromText(labSource.value, { resetTime: false })) return;
    state.dirty = true;
    animateRunBadge();
  });
  $("#lab-copy")?.addEventListener("click", (event) => writeClipboard(labSource.value, event.currentTarget));
  $("#lab-download")?.addEventListener("click", () => {
    const blob = new Blob([labSource.value], { type: "text/plain" });
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = "project.tved";
    a.click();
    window.setTimeout(() => URL.revokeObjectURL(a.href), 1500);
  });

  labPlay?.addEventListener("click", () => {
    if (state.rendering) return;
    state.playing = !state.playing;
    state.lastTs = 0;
    state.dirty = true;
    syncPreviewAudio(state.time);
  });

  labRange?.addEventListener("input", () => {
    if (!state.project || state.rendering) return;
    state.time = clamp(Number(labRange.value), 0, state.project.length);
    state.lastDrawnTime = -1;
    state.activeClipIdx = -1;
    state.dirty = true;
    seekPreviewAudio(state.time, true);
    syncPreviewAudio(state.time);
  });

  const labVolume = $("#lab-volume");
  const labMute = $("#lab-mute");
  labVolume?.addEventListener("input", () => {
    state.volume = clamp(Number(labVolume.value), 0, 1);
    state.muted = state.volume <= 0.001;
    updateVolumeUI();
    syncPreviewAudio(state.time);
  });
  labMute?.addEventListener("click", () => {
    state.muted = !state.muted;
    if (!state.muted && state.volume <= 0.001) state.volume = 0.8;
    updateVolumeUI();
    syncPreviewAudio(state.time);
  });

  labRender?.addEventListener("click", startRender);
  labStopRender?.addEventListener("click", () => finishRender(true));
  $("#lab-log-copy")?.addEventListener("click", (event) => writeClipboard(renderLogEl?.textContent || "", event.currentTarget));
  $("#lab-log-clear")?.addEventListener("click", () => {
    if (renderLogEl) renderLogEl.textContent = "";
    setRenderStatus("ready");
    setRenderProgress(0);
  });

  $("#lab-upload")?.addEventListener("click", () => $("#lab-file")?.click());
  $("#lab-file")?.addEventListener("change", (event) => loadMediaFile(event.target.files?.[0]));
  $("#lab-load-tved")?.addEventListener("click", () => $("#lab-tved-file")?.click());
  $("#lab-tved-file")?.addEventListener("change", (event) => {
    loadTvedProjectFile(event.target.files?.[0]);
    event.target.value = "";
  });
  $("#lab-source-reset")?.addEventListener("click", () => {
    if (state.rendering) return;
    loadDemoMedia();
    state.time = 0;
    state.dirty = true;
  });

  if (labDrop) {
    ["dragenter", "dragover"].forEach((ev) => labDrop.addEventListener(ev, (event) => {
      event.preventDefault();
      labDrop.classList.add("is-dragging");
    }));
    ["dragleave", "drop"].forEach((ev) => labDrop.addEventListener(ev, (event) => {
      event.preventDefault();
      labDrop.classList.remove("is-dragging");
    }));
    labDrop.addEventListener("drop", (event) => {
      const file = event.dataTransfer?.files?.[0];
      if (!file) return;
      if (/\.(tved|txt)$/i.test(file.name)) loadTvedProjectFile(file);
      else loadMediaFile(file);
    });
  }

  $$(".chip[data-preset]").forEach((chip) => {
    chip.addEventListener("click", () => applyPreset(chip.dataset.preset));
  });

  function animateRunBadge() {
    if (!labStatus) return;
    const old = labStatus.textContent;
    labStatus.textContent = "rendering preview…";
    window.setTimeout(() => { labStatus.textContent = old; }, 550);
  }

  if (labSource) {
    const demoAudio = new Audio("assets/demo-audio.m4a");
    demoAudio.loop = false;
    demoAudio.preload = "auto";
    mediaPool.appendChild(demoAudio);
    demoAudio.volume = state.muted ? 0 : state.volume;
    demoAudio.muted = state.muted;
    demoAudio.addEventListener("loadeddata", () => {
      if (source.kind === "demo") {
        source.audioAvailable = true;
        stageAudioBadge();
        if (state.playing) demoAudio.play().catch(() => {});
      }
    }, { once: true });
    demoAudio.addEventListener("error", () => {
      if (source.kind === "demo") {
        source.audioAvailable = false;
        stageAudioBadge();
      }
    }, { once: true });
    demoAudio.addEventListener("ended", () => {
      if (!state.playing || source.kind !== "demo") return;
      try { demoAudio.currentTime = 0; demoAudio.play().catch(() => {}); } catch { /* ignore */ }
    });
    source.demoAudio = demoAudio;
    source.audioAvailable = true;
    labSource.value = PRESETS.newblue;
    updateLineNumbers();
    loadDemoMedia();
    setProjectFromText(PRESETS.newblue, { resetTime: true });
    state.time = 0;
    state.dirty = true;
    updateVolumeUI();
    stageAudioBadge();
    requestAnimationFrame(labLoop);
  }

  if (new URLSearchParams(location.search).has("debug")) {
    window.__tvedLabDebug = { state, source };
  }
})();
