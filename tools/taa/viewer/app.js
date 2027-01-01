/* Copyright (C) 2026 The Android Open Source Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Security note: All DOM updates strictly use createElement / textContent / replaceChildren.
 * No innerHTML, outerHTML, insertAdjacentHTML, document.write, eval, or blocking dialogs are used.
 */

(function () {
  "use strict";

  const REF_SOURCE_ID = "__ref__";
  const RUN_COLORS = [
    "#4da3ff",
    "#ff8a3d",
    "#3ddc97",
    "#c77dff",
    "#ffd166",
    "#ff5c77",
    "#2ec4b6",
    "#f78fb3",
  ];
  const REF_COLOR = "#94a3b8";
  const ZOOM_STOPS = [0.5, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32];

  // Exact IEC 61966-2-1 sRGB -> Linear LUT matching taa_metrics.cpp
  const SRGB_TO_LINEAR = new Float32Array(256);
  for (let i = 0; i < 256; i++) {
    const c = i / 255.0;
    SRGB_TO_LINEAR[i] = c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4);
  }

  // Perceptual 256-entry Inferno colormap LUT (RGB)
  const INFERNO_STOPS = [
    [0.0, [20, 11, 53]],
    [0.25, [87, 16, 110]],
    [0.5, [188, 55, 84]],
    [0.75, [249, 142, 9]],
    [1.0, [252, 255, 164]],
  ];
  const INFERNO_LUT = new Uint8Array(256 * 3);
  for (let i = 0; i < 256; i++) {
    const t = i / 255.0;
    let s0 = INFERNO_STOPS[0];
    let s1 = INFERNO_STOPS[INFERNO_STOPS.length - 1];
    for (let j = 0; j < INFERNO_STOPS.length - 1; j++) {
      if (t >= INFERNO_STOPS[j][0] && t <= INFERNO_STOPS[j + 1][0]) {
        s0 = INFERNO_STOPS[j];
        s1 = INFERNO_STOPS[j + 1];
        break;
      }
    }
    const span = Math.max(1e-6, s1[0] - s0[0]);
    const u = (t - s0[0]) / span;
    INFERNO_LUT[i * 3 + 0] = Math.round(s0[1][0] + u * (s1[1][0] - s0[1][0]));
    INFERNO_LUT[i * 3 + 1] = Math.round(s0[1][1] + u * (s1[1][1] - s0[1][1]));
    INFERNO_LUT[i * 3 + 2] = Math.round(s0[1][2] + u * (s1[1][2] - s0[1][2]));
  }

  // Safe DOM helper
  function el(tag, props, ...children) {
    const node = document.createElement(tag);
    if (props) {
      for (const [k, v] of Object.entries(props)) {
        if (v === undefined || v === null) continue;
        if (k === "className") {
          node.className = v;
        } else if (k === "textContent") {
          node.textContent = String(v);
        } else if (k === "dataset") {
          for (const [dk, dv] of Object.entries(v)) {
            node.dataset[dk] = String(dv);
          }
        } else if (k.startsWith("on") && typeof v === "function") {
          node.addEventListener(k.slice(2).toLowerCase(), v);
        } else {
          node.setAttribute(k, String(v));
        }
      }
    }
    for (const child of children) {
      if (child === null || child === undefined || child === false) continue;
      if (typeof child === "string" || typeof child === "number") {
        node.appendChild(document.createTextNode(String(child)));
      } else {
        node.appendChild(child);
      }
    }
    return node;
  }

  function makeSwatchCanvas(color, size) {
    const c = document.createElement("canvas");
    c.width = size;
    c.height = size;
    c.className = size <= 9 ? "run-swatch" : "swatch-canvas";
    const ctx = c.getContext("2d");
    ctx.fillStyle = color;
    ctx.fillRect(0, 0, size, size);
    return c;
  }

  // Application State
  const state = {
    manifest: null,
    runs: [],
    runsById: new Map(),
    enabledRunIds: new Set(),
    showReferenceInGrid: true,

    selectedScenarioKey: null,
    categoryFilter: "all",
    scenarioSort: "default",

    layout: "grid", // 'grid' | 'split' | 'flip' | 'pipeline'
    splitSourceA: null,
    splitSourceB: null,
    splitVertical: true,
    splitRatio: 0.5,
    flipSource: null,
    flipAltSource: null,
    pipelineSourceId: null,
    pipelineSlot6: "heatmap",

    layer: "capture", // 'capture' | 'heatmap' | 'signed' | 'flicker' | 'diff_png' | 'dev_*'
    compareRefId: REF_SOURCE_ID,
    errorMode: "linear_rgb", // 'linear_rgb' | 'linear_luma' | 'srgb_lsb'
    flickerMode: "residual", // 'residual' | 'raw'
    threshold: 0.02, // in linear [0..1] (or converted for LSB)
    gain: 8,
    maskMode: "off", // 'off' | 'outline' | 'gate'

    // Dev Inspector controls
    devEv: 0.0,
    devCurve: "reinhard", // 'reinhard' | 'srgb' | 'linear'
    devShowNan: true,
    devDepthMode: "auto", // 'auto' | 'log_view_z' | 'raw'
    devDepthCmap: "inferno", // 'inferno' | 'gray'
    devMvScalePx: 8,
    devShowQuiver: true,
    devShowPadding: false,
    devWarpSource: "mv", // 'mv' | 'cam'
    devWarpGain: 8,
    includeWarmup: false,
    inspectorTab: "metrics", // 'metrics' | 'metadata'

    frameIndex: 0,
    frameCount: 1,
    captureFrameCount: 1,
    timelineEntries: [], // [{ kind: 'warmup'|'capture', index, devKey, label }]
    playing: false,
    playDirection: 1,
    loopMode: "loop",
    fps: 8,
    lastTickMs: 0,

    chartMetric: "edge_rmse",

    zoomMode: 0, // 0 = Fit, >0 = explicit texel scale
    centerX: 0.5, // normalized [0..1] image focus center
    centerY: 0.5,

    hoverPixel: null, // {x, y}
    pinnedPixel: null, // {x, y}
    loupeSourceId: null,

    // Per-scenario decoded RGBA & Dev tensor caches
    scenarioCacheKey: null,
    loadGeneration: 0,
    imageWidth: 512,
    imageHeight: 512,
    flipLegacyPngs: false,
    // Map<sourceId, { captures: Map<k, ImageEntry>, diffs: Map<k, ImageEntry> }>
    frameBuffers: new Map(),
    referenceBuffers: new Map(), // Map<k, ImageEntry>
    maskBuffer: null, // Uint8Array(W*H) 0 or 255
    flickerCache: new Map(),
    processedCanvasCache: new Map(),
    devManifests: new Map(), // Map<sourceId, devFramesJson>
    devTensorCache: new Map(), // LRU Map<cacheKey, ParsedNpy>
    devTensorInflight: new Map(), // Map<cacheKey, Promise>
    devRedrawQueued: false,

    tileViews: [], // [{ mode, sourceId, sourceIdB, forcedLayer, canvas, badgeEl }]
  };

  // Offscreen scratch canvas for decoding PNG -> ImageData
  const decodeCanvas = document.createElement("canvas");
  const decodeCtx = decodeCanvas.getContext("2d", { willReadFrequently: true });

  // IEEE-754 float16 -> float32 decoder preserving subnormals, signed zero, Inf, and NaN
  const _f32ScratchBuf = new ArrayBuffer(4);
  const _u32ScratchView = new Uint32Array(_f32ScratchBuf);
  const _f32ScratchView = new Float32Array(_f32ScratchBuf);

  function halfToFloat(h) {
    const sign = (h & 0x8000) << 16;
    const exp = (h >> 10) & 0x1f;
    const mant = h & 0x03ff;
    if (exp === 0) {
      if (mant === 0) {
        _u32ScratchView[0] = sign;
        return _f32ScratchView[0];
      }
      let m = mant;
      let e = -14;
      while ((m & 0x0400) === 0) {
        m <<= 1;
        e--;
      }
      m &= 0x03ff;
      _u32ScratchView[0] = sign | ((e + 127) << 23) | (m << 13);
      return _f32ScratchView[0];
    }
    if (exp === 31) {
      _u32ScratchView[0] = sign | 0x7f800000 | (mant ? (mant << 13) | 0x00400000 : 0);
      return _f32ScratchView[0];
    }
    _u32ScratchView[0] = sign | ((exp + 112) << 23) | (mant << 13);
    return _f32ScratchView[0];
  }

  function parseNpy(arrayBuffer) {
    if (!arrayBuffer || arrayBuffer.byteLength < 10) {
      throw new Error("Truncated .npy buffer");
    }
    const bytes = new Uint8Array(arrayBuffer);
    if (
      bytes[0] !== 0x93 ||
      bytes[1] !== 0x4e ||
      bytes[2] !== 0x55 ||
      bytes[3] !== 0x4d ||
      bytes[4] !== 0x50 ||
      bytes[5] !== 0x59
    ) {
      throw new Error("Invalid .npy magic");
    }
    const view = new DataView(arrayBuffer);
    const major = view.getUint8(6);
    const headerLen = major === 1 ? view.getUint16(8, true) : view.getUint32(8, true);
    const preambleLen = major === 1 ? 10 : 12;
    const dataOffset = preambleLen + headerLen;
    if (dataOffset > arrayBuffer.byteLength) {
      throw new Error("Invalid .npy header length");
    }
    const headerStr = new TextDecoder("latin1").decode(
      new Uint8Array(arrayBuffer, preambleLen, headerLen)
    );
    const descrMatch = /'descr'\s*:\s*'([^']+)'/.exec(headerStr);
    const shapeMatch = /'shape'\s*:\s*\(([^)]*)\)/.exec(headerStr);
    if (!descrMatch || !shapeMatch) {
      throw new Error("Malformed .npy header");
    }
    const descr = descrMatch[1];
    const shape = shapeMatch[1]
      .split(",")
      .map((s) => s.trim())
      .filter((s) => s.length > 0)
      .map((s) => Number(s));
    if (shape.length < 2 || shape.some((n) => !Number.isFinite(n) || n <= 0)) {
      throw new Error("Invalid .npy shape");
    }
    let count = 1;
    for (const d of shape) count *= d;

    let data;
    if (descr === "<f2" || descr === "f2") {
      if (dataOffset + count * 2 > arrayBuffer.byteLength) {
        throw new Error("Truncated float16 .npy payload");
      }
      data = new Float32Array(count);
      for (let i = 0; i < count; i++) {
        data[i] = halfToFloat(view.getUint16(dataOffset + i * 2, true));
      }
    } else if (descr === "<f4" || descr === "f4") {
      if (dataOffset + count * 4 > arrayBuffer.byteLength) {
        throw new Error("Truncated float32 .npy payload");
      }
      if (dataOffset % 4 === 0) {
        data = new Float32Array(arrayBuffer, dataOffset, count);
      } else {
        data = new Float32Array(count);
        for (let i = 0; i < count; i++) {
          data[i] = view.getFloat32(dataOffset + i * 4, true);
        }
      }
    } else if (descr === "|u1" || descr === "u1") {
      if (dataOffset + count > arrayBuffer.byteLength) {
        throw new Error("Truncated uint8 .npy payload");
      }
      data = new Uint8Array(arrayBuffer, dataOffset, count);
    } else {
      throw new Error(`Unsupported .npy dtype: ${descr}`);
    }

    return {
      descr,
      shape,
      height: shape[0],
      width: shape[1],
      channels: shape.length >= 3 ? shape[2] : 1,
      data,
    };
  }

  function isDevLayer(layer) {
    return typeof layer === "string" && layer.startsWith("dev_");
  }

  function mat4Mul(a, b) {
    const out = new Float64Array(16);
    for (let col = 0; col < 4; col++) {
      const b0 = b[col * 4];
      const b1 = b[col * 4 + 1];
      const b2 = b[col * 4 + 2];
      const b3 = b[col * 4 + 3];
      for (let row = 0; row < 4; row++) {
        out[col * 4 + row] =
          a[row] * b0 + a[4 + row] * b1 + a[8 + row] * b2 + a[12 + row] * b3;
      }
    }
    return out;
  }

  function mat4Invert(m) {
    const a = new Float64Array(16);
    const inv = new Float64Array(16);
    for (let r = 0; r < 4; r++) {
      for (let c = 0; c < 4; c++) {
        a[r * 4 + c] = m[c * 4 + r];
        inv[r * 4 + c] = r === c ? 1.0 : 0.0;
      }
    }
    for (let col = 0; col < 4; col++) {
      let pivot = col;
      let maxAbs = Math.abs(a[col * 4 + col]);
      for (let r = col + 1; r < 4; r++) {
        const v = Math.abs(a[r * 4 + col]);
        if (v > maxAbs) {
          maxAbs = v;
          pivot = r;
        }
      }
      if (maxAbs < 1e-18) return null;
      if (pivot !== col) {
        for (let c = 0; c < 4; c++) {
          const tA = a[col * 4 + c];
          a[col * 4 + c] = a[pivot * 4 + c];
          a[pivot * 4 + c] = tA;
          const tI = inv[col * 4 + c];
          inv[col * 4 + c] = inv[pivot * 4 + c];
          inv[pivot * 4 + c] = tI;
        }
      }
      const diag = a[col * 4 + col];
      for (let c = 0; c < 4; c++) {
        a[col * 4 + c] /= diag;
        inv[col * 4 + c] /= diag;
      }
      for (let r = 0; r < 4; r++) {
        if (r === col) continue;
        const factor = a[r * 4 + col];
        if (factor === 0) continue;
        for (let c = 0; c < 4; c++) {
          a[r * 4 + c] -= factor * a[col * 4 + c];
          inv[r * 4 + c] -= factor * inv[col * 4 + c];
        }
      }
    }
    const out = new Float64Array(16);
    for (let r = 0; r < 4; r++) {
      for (let c = 0; c < 4; c++) {
        out[c * 4 + r] = inv[r * 4 + c];
      }
    }
    return out;
  }

  function reconstructViewDistance(depthVal, projMat) {
    if (!Number.isFinite(depthVal) || !Array.isArray(projMat) || projMat.length < 16) {
      return NaN;
    }
    const denom = depthVal * projMat[11] - projMat[10];
    if (Math.abs(denom) < 1e-12) return Infinity;
    const vz = (projMat[14] - depthVal * projMat[15]) / denom;
    return Math.abs(vz);
  }

  function linearToSrgbByte(c) {
    if (!Number.isFinite(c) || c <= 0) return 0;
    const clamped = c >= 1 ? 1 : c;
    const s = clamped <= 0.0031308 ? clamped * 12.92 : 1.055 * Math.pow(clamped, 1.0 / 2.4) - 0.055;
    return Math.min(255, Math.max(0, Math.round(s * 255)));
  }

  function toneMapHdrChannel(v, expMult, curve) {
    const s = v * expMult;
    if (curve === "linear") {
      return Math.min(255, Math.max(0, Math.round(Math.min(1, Math.max(0, s)) * 255)));
    }
    if (curve === "srgb") {
      return linearToSrgbByte(s);
    }
    const pos = s > 0 ? s / (1.0 + s) : 0;
    return linearToSrgbByte(pos);
  }

  function hsvToRgbBytes(h, s, v) {
    const hh = ((h % 1) + 1) % 1;
    const i = Math.floor(hh * 6);
    const f = hh * 6 - i;
    const p = v * (1 - s);
    const q = v * (1 - f * s);
    const t = v * (1 - (1 - f) * s);
    let r = 0,
      g = 0,
      b = 0;
    switch (i % 6) {
      case 0: r = v; g = t; b = p; break;
      case 1: r = q; g = v; b = p; break;
      case 2: r = p; g = v; b = t; break;
      case 3: r = p; g = q; b = v; break;
      case 4: r = t; g = p; b = v; break;
      case 5: r = v; g = p; b = q; break;
    }
    return [Math.round(r * 255), Math.round(g * 255), Math.round(b * 255)];
  }

  function getRunColor(sourceId) {
    if (sourceId === REF_SOURCE_ID) return REF_COLOR;
    const idx = state.runs.findIndex((r) => r.id === sourceId);
    return idx >= 0 ? RUN_COLORS[idx % RUN_COLORS.length] : "#4da3ff";
  }

  function getSourceLabel(sourceId) {
    if (sourceId === REF_SOURCE_ID) return "Ground Truth Ref";
    const r = state.runsById.get(sourceId);
    return r ? r.label : String(sourceId);
  }

  function getScenarioEntry(run, scenarioKey) {
    if (!run || !run.scenarios) return null;
    return run.scenarios[scenarioKey] || null;
  }

  function getAllSourceOptions() {
    const list = [{ id: REF_SOURCE_ID, label: "Ground Truth Reference" }];
    for (const r of state.runs) {
      list.push({ id: r.id, label: r.label });
    }
    return list;
  }

  // Image loading & decoding
  function loadImageElement(url) {
    return new Promise((resolve, reject) => {
      const img = new Image();
      img.decoding = "async";
      img.onload = () => resolve(img);
      img.onerror = () => reject(new Error("Failed to load image"));
      img.src = url;
    });
  }

  async function decodeUrlToEntry(url, flipY) {
    const img = await loadImageElement(url);
    const w = img.naturalWidth || img.width;
    const h = img.naturalHeight || img.height;
    if (flipY) {
      const c = document.createElement("canvas");
      c.width = w;
      c.height = h;
      const ctx = c.getContext("2d", { willReadFrequently: true });
      ctx.save();
      ctx.translate(0, h);
      ctx.scale(1, -1);
      ctx.drawImage(img, 0, 0);
      ctx.restore();
      const imageData = ctx.getImageData(0, 0, w, h);
      return { img: c, width: w, height: h, rgba: imageData.data };
    }
    if (decodeCanvas.width !== w || decodeCanvas.height !== h) {
      decodeCanvas.width = w;
      decodeCanvas.height = h;
    }
    decodeCtx.clearRect(0, 0, w, h);
    decodeCtx.drawImage(img, 0, 0);
    const imageData = decodeCtx.getImageData(0, 0, w, h);
    return { img, width: w, height: h, rgba: imageData.data };
  }

  function clearDerivedCaches() {
    state.processedCanvasCache.clear();
  }

  function hasAnyActiveDevManifest() {
    return state.devManifests.size > 0;
  }

  function getPrimaryDevSourceId() {
    const candidates = [
      state.layout === "pipeline" ? state.pipelineSourceId : null,
      state.loupeSourceId,
      state.flipSource,
      ...state.runs.filter((r) => state.enabledRunIds.has(r.id)).map((r) => r.id),
      ...state.runs.map((r) => r.id),
    ];
    for (const sid of candidates) {
      if (sid && state.devManifests.has(sid)) return sid;
    }
    return null;
  }

  function getWarmupCountForPrimaryDev() {
    const sid = getPrimaryDevSourceId();
    if (!sid) return 0;
    const dm = state.devManifests.get(sid);
    if (!dm || !Array.isArray(dm.frames)) return 0;
    return dm.frames.filter((f) => f.phase === "warmup").length;
  }

  function rebuildTimelineEntries(preserveCaptureIdx) {
    const prevEntry = state.timelineEntries[state.frameIndex] || null;
    const desiredKind = preserveCaptureIdx ? prevEntry?.kind || "capture" : "capture";
    const desiredIdx = preserveCaptureIdx ? (prevEntry ? prevEntry.index : 0) : 0;

    const entries = [];
    const primaryDevId = getPrimaryDevSourceId();
    const dm = primaryDevId ? state.devManifests.get(primaryDevId) : null;
    if (state.includeWarmup && dm && Array.isArray(dm.frames)) {
      for (const f of dm.frames) {
        if (f.phase === "warmup") {
          const pad = String(f.index).padStart(2, "0");
          entries.push({ kind: "warmup", index: f.index, devKey: f.key, label: `W${pad}` });
        }
      }
    }

    const capCount = Math.max(1, state.captureFrameCount);
    for (let k = 0; k < capCount; k++) {
      const pad = String(k).padStart(2, "0");
      entries.push({ kind: "capture", index: k, devKey: `capture_${pad}`, label: `C${pad}` });
    }

    state.timelineEntries = entries;
    state.frameCount = Math.max(1, entries.length);

    let nextIdx = entries.findIndex((e) => e.kind === desiredKind && e.index === desiredIdx);
    if (nextIdx < 0) {
      nextIdx = entries.findIndex((e) => e.kind === "capture");
    }
    state.frameIndex = Math.max(0, Math.min(state.frameCount - 1, nextIdx >= 0 ? nextIdx : 0));
  }

  function getTimelineEntry(timelineIdx) {
    const idx = timelineIdx === undefined ? state.frameIndex : timelineIdx;
    if (idx >= 0 && idx < state.timelineEntries.length) {
      return state.timelineEntries[idx];
    }
    const pad = String(Math.max(0, idx)).padStart(2, "0");
    return { kind: "capture", index: Math.max(0, idx), devKey: `capture_${pad}`, label: `C${pad}` };
  }

  function getCaptureIndexForTimeline(timelineIdx) {
    const ent = getTimelineEntry(timelineIdx);
    return ent.kind === "capture" ? ent.index : -1;
  }

  function getWarmupOffsetInTimeline() {
    let n = 0;
    for (const e of state.timelineEntries) {
      if (e.kind === "warmup") n++;
      else break;
    }
    return n;
  }

  function getDevFrameRecord(sourceId, devKey) {
    const dm = state.devManifests.get(sourceId);
    if (!dm || !Array.isArray(dm.frames)) return null;
    for (let i = 0; i < dm.frames.length; i++) {
      if (dm.frames[i].key === devKey) return dm.frames[i];
    }
    return null;
  }

  function getPreviousDevFrameRecord(sourceId, devKey) {
    const dm = state.devManifests.get(sourceId);
    if (!dm || !Array.isArray(dm.frames)) return null;
    for (let i = 0; i < dm.frames.length; i++) {
      if (dm.frames[i].key === devKey) {
        return i > 0 ? dm.frames[i - 1] : null;
      }
    }
    return null;
  }

  function scheduleDevRedraw() {
    if (state.devRedrawQueued) return;
    state.devRedrawQueued = true;
    requestAnimationFrame(() => {
      state.devRedrawQueued = false;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
      if (state.inspectorTab === "metadata") {
        renderDevMetadataPanel();
      }
    });
  }

  function devTensorCacheKey(sourceId, devKey, bufName) {
    return `${state.scenarioCacheKey}|${sourceId}|${devKey}|${bufName}`;
  }

  function fetchDevTensor(sourceId, devKey, bufName) {
    const cacheKey = devTensorCacheKey(sourceId, devKey, bufName);
    if (state.devTensorCache.has(cacheKey)) {
      return Promise.resolve(state.devTensorCache.get(cacheKey));
    }
    if (state.devTensorInflight.has(cacheKey)) {
      return state.devTensorInflight.get(cacheKey);
    }
    const run = state.runsById.get(sourceId);
    const sc = getScenarioEntry(run, state.selectedScenarioKey);
    const frameRec = getDevFrameRecord(sourceId, devKey);
    const fileInfo = frameRec?.files?.[bufName];
    const prefix = sc?.assets?.dev?.tensor_url_prefix;
    if (!prefix || !fileInfo || !fileInfo.npy) {
      return Promise.resolve(null);
    }
    const gen = state.loadGeneration;
    const url = `${prefix}${encodeURIComponent(fileInfo.npy)}`;
    const promise = fetch(url, { cache: "force-cache" })
      .then((resp) => {
        if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
        return resp.arrayBuffer();
      })
      .then((buf) => {
        if (gen !== state.loadGeneration) return null;
        const parsed = parseNpy(buf);
        if (state.devTensorCache.size >= 64) {
          const oldest = state.devTensorCache.keys().next().value;
          state.devTensorCache.delete(oldest);
        }
        state.devTensorCache.set(cacheKey, parsed);
        scheduleDevRedraw();
        return parsed;
      })
      .catch(() => null)
      .finally(() => {
        state.devTensorInflight.delete(cacheKey);
      });
    state.devTensorInflight.set(cacheKey, promise);
    return promise;
  }

  function getDevTensor(sourceId, devKey, bufName) {
    const cacheKey = devTensorCacheKey(sourceId, devKey, bufName);
    if (state.devTensorCache.has(cacheKey)) {
      const val = state.devTensorCache.get(cacheKey);
      state.devTensorCache.delete(cacheKey);
      state.devTensorCache.set(cacheKey, val);
      return { tensor: val, pending: false };
    }
    const frameRec = getDevFrameRecord(sourceId, devKey);
    if (!frameRec?.files?.[bufName]?.npy) {
      return { tensor: null, pending: false };
    }
    fetchDevTensor(sourceId, devKey, bufName);
    return { tensor: null, pending: true };
  }

  function prefetchDevTensorsForCurrentFrame() {
    if (!hasAnyActiveDevManifest()) return;
    const entry = getTimelineEntry(state.frameIndex);
    const sourcesToWarm =
      state.layout === "pipeline" && state.pipelineSourceId
        ? [state.pipelineSourceId]
        : state.runs.filter((r) => state.enabledRunIds.has(r.id)).map((r) => r.id);
    const bufs = ["color", "depth", "mv", "output_hdr"];
    for (const sid of sourcesToWarm) {
      if (!state.devManifests.has(sid)) continue;
      const curRec = getDevFrameRecord(sid, entry.devKey);
      if (curRec) {
        for (const b of bufs) {
          if (curRec.files?.[b]?.npy) fetchDevTensor(sid, entry.devKey, b);
        }
      }
      const prevRec = getPreviousDevFrameRecord(sid, entry.devKey);
      if (prevRec && prevRec.files?.color?.npy) {
        fetchDevTensor(sid, prevRec.key, "color");
      }
    }
  }

  function syncDevControlsAvailability() {
    const hasDev = hasAnyActiveDevManifest();
    const pipelineBtn = document.getElementById("btn-layout-pipeline");
    const devOptGroup = document.getElementById("dev-layer-optgroup");
    const metaTabBtn = document.getElementById("btn-tab-metadata");
    const warmupBtn = document.getElementById("btn-include-warmup");

    pipelineBtn.classList.toggle("hidden", !hasDev);
    devOptGroup.disabled = !hasDev;
    metaTabBtn.classList.toggle("hidden", !hasDev);

    const warmupCount = getWarmupCountForPrimaryDev();
    warmupBtn.classList.toggle("hidden", !hasDev || warmupCount === 0);
    warmupBtn.classList.toggle("active", state.includeWarmup);
    warmupBtn.textContent = warmupCount > 0 ? `Warmup (${warmupCount})` : "Warmup";

    if (!hasDev) {
      if (state.layout === "pipeline") state.layout = "grid";
      if (isDevLayer(state.layer)) {
        state.layer = "capture";
        document.getElementById("select-layer").value = "capture";
      }
      if (state.inspectorTab === "metadata") state.inspectorTab = "metrics";
      if (state.includeWarmup) {
        state.includeWarmup = false;
        rebuildTimelineEntries(false);
      }
    }
  }

  async function loadScenarioAssets(scenarioKey) {
    const gen = ++state.loadGeneration;
    state.scenarioCacheKey = scenarioKey;
    state.frameBuffers.clear();
    state.referenceBuffers.clear();
    state.maskBuffer = null;
    state.flickerCache.clear();
    state.devManifests.clear();
    state.devTensorCache.clear();
    state.devTensorInflight.clear();
    state.flipLegacyPngs = false;
    clearDerivedCaches();

    const loadingEl = document.getElementById("loading-indicator");
    loadingEl.classList.remove("hidden");

    // Step 1: Fetch dev_frames.json manifests first for orientation & warmup frames
    const devManifestTasks = [];
    for (const r of state.runs) {
      const sc = getScenarioEntry(r, scenarioKey);
      const manifestUrl = sc?.assets?.dev?.manifest_url;
      if (!manifestUrl) continue;
      devManifestTasks.push(
        fetch(manifestUrl, { cache: "no-store" })
          .then((resp) => (resp.ok ? resp.json() : null))
          .then((dm) => {
            if (gen !== state.loadGeneration || !dm) return;
            state.devManifests.set(r.id, dm);
          })
          .catch(() => {})
      );
    }
    if (devManifestTasks.length > 0) {
      await Promise.all(devManifestTasks);
      if (gen !== state.loadGeneration) return;
    }

    for (const dm of state.devManifests.values()) {
      if (dm.origin === "top-left" && dm.capture_png_origin === "bottom-left") {
        state.flipLegacyPngs = true;
        break;
      }
    }

    // Determine capture frame count from series, PNG assets, and dev manifests
    let maxFrames = 0;
    for (const r of state.runs) {
      const sc = getScenarioEntry(r, scenarioKey);
      if (!sc) continue;
      if (sc.assets && Array.isArray(sc.assets.frame_indices) && sc.assets.frame_indices.length > 0) {
        const lastIdx = sc.assets.frame_indices[sc.assets.frame_indices.length - 1];
        maxFrames = Math.max(maxFrames, lastIdx + 1);
      } else if (sc.assets && sc.assets.perf_capture) {
        maxFrames = Math.max(maxFrames, 1);
      }
      if (sc.series) {
        for (const [sName, arr] of Object.entries(sc.series)) {
          if (sName === "frame_gpu_ms") continue;
          if (Array.isArray(arr)) maxFrames = Math.max(maxFrames, arr.length);
        }
      }
      const dm = state.devManifests.get(r.id);
      if (dm && Array.isArray(dm.frames)) {
        for (const f of dm.frames) {
          if (f.phase === "capture" && typeof f.index === "number") {
            maxFrames = Math.max(maxFrames, f.index + 1);
          }
        }
        const firstDisp = dm.frames[0]?.dispatch;
        if (firstDisp && Array.isArray(firstDisp.target_viewport) && firstDisp.target_viewport[2] > 0) {
          state.imageWidth = firstDisp.target_viewport[2];
          state.imageHeight = firstDisp.target_viewport[3];
        }
      }
    }
    if (maxFrames === 0) {
      for (const r of state.runs) {
        const sc = getScenarioEntry(r, scenarioKey);
        if (sc && sc.series && Array.isArray(sc.series.frame_gpu_ms)) {
          maxFrames = Math.max(maxFrames, sc.series.frame_gpu_ms.length);
        }
      }
    }
    state.captureFrameCount = Math.max(1, maxFrames);
    rebuildTimelineEntries(false);
    syncDevControlsAvailability();
    syncPipelineSourceSelect();
    syncFrameControls();

    const flipY = state.flipLegacyPngs;
    const tasks = [];
    let refSourceAssets = null;
    for (const r of state.runs) {
      const sc = getScenarioEntry(r, scenarioKey);
      if (!sc || !sc.assets) continue;
      if (!refSourceAssets && (Object.keys(sc.assets.references || {}).length > 0 || sc.assets.perf_aliased_reference)) {
        refSourceAssets = sc.assets;
      }
      const runEntry = { captures: new Map(), diffs: new Map() };
      state.frameBuffers.set(r.id, runEntry);

      const capMap = sc.assets.captures || {};
      const capKeys = Object.keys(capMap);
      if (capKeys.length > 0) {
        for (const kStr of capKeys) {
          const k = Number(kStr);
          const url = capMap[kStr];
          tasks.push(
            decodeUrlToEntry(url, flipY)
              .then((decoded) => {
                if (gen !== state.loadGeneration) return;
                state.imageWidth = decoded.width;
                state.imageHeight = decoded.height;
                runEntry.captures.set(k, decoded);
              })
              .catch(() => {})
          );
        }
      } else if (sc.assets.perf_capture) {
        tasks.push(
          decodeUrlToEntry(sc.assets.perf_capture, flipY)
            .then((decoded) => {
              if (gen !== state.loadGeneration) return;
              state.imageWidth = decoded.width;
              state.imageHeight = decoded.height;
              runEntry.captures.set(0, decoded);
            })
            .catch(() => {})
        );
      }

      const diffMap = sc.assets.diffs || {};
      for (const [kStr, url] of Object.entries(diffMap)) {
        const k = Number(kStr);
        tasks.push(
          decodeUrlToEntry(url, flipY)
            .then((decoded) => {
              if (gen !== state.loadGeneration) return;
              runEntry.diffs.set(k, decoded);
            })
            .catch(() => {})
        );
      }
    }

    if (refSourceAssets) {
      const refMap = refSourceAssets.references || {};
      const refKeys = Object.keys(refMap);
      if (refKeys.length > 0) {
        for (const kStr of refKeys) {
          const k = Number(kStr);
          tasks.push(
            decodeUrlToEntry(refMap[kStr], flipY)
              .then((decoded) => {
                if (gen !== state.loadGeneration) return;
                state.imageWidth = decoded.width;
                state.imageHeight = decoded.height;
                state.referenceBuffers.set(k, decoded);
              })
              .catch(() => {})
          );
        }
      } else if (refSourceAssets.perf_aliased_reference) {
        tasks.push(
          decodeUrlToEntry(refSourceAssets.perf_aliased_reference, flipY)
            .then((decoded) => {
              if (gen !== state.loadGeneration) return;
              state.referenceBuffers.set(0, decoded);
            })
            .catch(() => {})
        );
      }

      if (refSourceAssets.mask) {
        tasks.push(
          decodeUrlToEntry(refSourceAssets.mask, flipY)
            .then((decoded) => {
              if (gen !== state.loadGeneration) return;
              const n = decoded.width * decoded.height;
              const mask = new Uint8Array(n);
              for (let i = 0; i < n; i++) {
                mask[i] = decoded.rgba[i * 4] > 127 ? 255 : 0;
              }
              state.maskBuffer = mask;
            })
            .catch(() => {})
        );
      }
    }

    await Promise.all(tasks);
    if (gen !== state.loadGeneration) return;

    loadingEl.classList.add("hidden");
    state.flickerCache.clear();
    clearDerivedCaches();
    prefetchDevTensorsForCurrentFrame();
    rebuildTiles();
    renderAll();
  }

  function getCaptureEntry(sourceId, captureIdx) {
    if (captureIdx < 0) return null;
    if (sourceId === REF_SOURCE_ID) {
      if (state.referenceBuffers.has(captureIdx)) {
        return state.referenceBuffers.get(captureIdx);
      }
      if (state.referenceBuffers.has(0)) {
        return state.referenceBuffers.get(0);
      }
      return null;
    }
    const runBuf = state.frameBuffers.get(sourceId);
    if (!runBuf) return null;
    if (runBuf.captures.has(captureIdx)) return runBuf.captures.get(captureIdx);
    if (runBuf.captures.has(0)) return runBuf.captures.get(0);
    return null;
  }

  function getDiffEntry(sourceId, captureIdx) {
    if (captureIdx < 0) return null;
    const runBuf = state.frameBuffers.get(sourceId);
    if (!runBuf) return null;
    return runBuf.diffs.get(captureIdx) || runBuf.diffs.get(0) || null;
  }

  function linearLumaAt(rgba, offset) {
    const r = SRGB_TO_LINEAR[rgba[offset]];
    const g = SRGB_TO_LINEAR[rgba[offset + 1]];
    const b = SRGB_TO_LINEAR[rgba[offset + 2]];
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
  }

  function pixelRmseLinear(rgbaA, rgbaB, offset) {
    const dr = SRGB_TO_LINEAR[rgbaA[offset]] - SRGB_TO_LINEAR[rgbaB[offset]];
    const dg = SRGB_TO_LINEAR[rgbaA[offset + 1]] - SRGB_TO_LINEAR[rgbaB[offset + 1]];
    const db = SRGB_TO_LINEAR[rgbaA[offset + 2]] - SRGB_TO_LINEAR[rgbaB[offset + 2]];
    return Math.sqrt((dr * dr + dg * dg + db * db) / 3.0);
  }

  // Per-pixel temporal standard deviation across frames 0..N-1
  function getFlickerMap(sourceId, mode) {
    const cacheKey = `${sourceId}|${mode}`;
    if (state.flickerCache.has(cacheKey)) {
      return state.flickerCache.get(cacheKey);
    }
    const runBuf = state.frameBuffers.get(sourceId);
    if (!runBuf || runBuf.captures.size < 2) {
      return null;
    }
    const frameKeys = Array.from(runBuf.captures.keys()).sort((a, b) => a - b);
    const first = runBuf.captures.get(frameKeys[0]);
    const w = first.width;
    const h = first.height;
    const nPix = w * h;
    const kCount = frameKeys.length;

    const mean = new Float32Array(nPix);
    const m2 = new Float32Array(nPix);

    for (let idx = 0; idx < kCount; idx++) {
      const k = frameKeys[idx];
      const cap = runBuf.captures.get(k);
      const ref = mode === "residual" ? getCaptureEntry(REF_SOURCE_ID, k) : null;
      const capRgba = cap.rgba;
      const refRgba = ref ? ref.rgba : null;
      const count = idx + 1;
      for (let p = 0; p < nPix; p++) {
        const off = p * 4;
        let val = linearLumaAt(capRgba, off);
        if (refRgba) {
          val -= linearLumaAt(refRgba, off);
        }
        const delta = val - mean[p];
        mean[p] += delta / count;
        const delta2 = val - mean[p];
        m2[p] += delta * delta2;
      }
    }

    const sigma = new Float32Array(nPix);
    const sorted = new Float32Array(nPix);
    for (let p = 0; p < nPix; p++) {
      const s = Math.sqrt(m2[p] / kCount);
      sigma[p] = s;
      sorted[p] = s;
    }
    sorted.sort();
    const top1Start = Math.max(0, Math.floor(nPix * 0.99));
    let sqSum = 0;
    let topCount = 0;
    for (let i = top1Start; i < nPix; i++) {
      sqSum += sorted[i] * sorted[i];
      topCount++;
    }
    const top1Rms = topCount > 0 ? Math.sqrt(sqSum / topCount) : 0;
    const res = { width: w, height: h, sigma, top1Rms };
    state.flickerCache.set(cacheKey, res);
    return res;
  }

  // Dev buffer viewport geometry & coordinate mapping helpers
  function getDevBufferSubrect(frameRec, isOutput) {
    const d = frameRec?.dispatch;
    if (!d) return null;
    const texSize = isOutput ? d.output_texture_size : d.source_texture_size;
    const vp = isOutput ? d.target_viewport : d.source_viewport;
    const vkOff = isOutput ? d.vk_target_view_offset : d.vk_source_view_offset;
    const texW = Array.isArray(texSize) && texSize[0] > 0 ? texSize[0] : state.imageWidth;
    const texH = Array.isArray(texSize) && texSize[1] > 0 ? texSize[1] : state.imageHeight;
    const vx = Array.isArray(vkOff) ? Math.max(0, Math.min(texW - 1, vkOff[0])) : 0;
    const vy = Array.isArray(vkOff) ? Math.max(0, Math.min(texH - 1, vkOff[1])) : 0;
    const vw = Array.isArray(vp) && vp[2] > 0 ? Math.min(texW - vx, vp[2]) : texW - vx;
    const vh = Array.isArray(vp) && vp[3] > 0 ? Math.min(texH - vy, vp[3]) : texH - vy;
    return { vx, vy, vw, vh, texW, texH };
  }

  function buildReprojectionContext(curRec, prevRec) {
    if (!curRec || !prevRec) return null;
    const curMat = curRec.matrices;
    const prevMat = prevRec.matrices;
    if (
      !Array.isArray(curMat?.vulkan_projection) ||
      !Array.isArray(curMat?.view) ||
      !Array.isArray(prevMat?.vulkan_projection) ||
      !Array.isArray(prevMat?.view)
    ) {
      return null;
    }
    const curVP = mat4Mul(curMat.vulkan_projection, curMat.view);
    const invCurVP = mat4Invert(curVP);
    if (!invCurVP) return null;
    const prevVP = mat4Mul(prevMat.vulkan_projection, prevMat.view);
    const prevFromCurClip = mat4Mul(prevVP, invCurVP);
    const curSub = getDevBufferSubrect(curRec, false);
    const prevSub = getDevBufferSubrect(prevRec, false);
    const jCur = curRec.dispatch?.jitter || [0, 0];
    const jPrev = prevRec.dispatch?.jitter || [0, 0];
    return { prevFromCurClip, curSub, prevSub, jCur, jPrev };
  }

  function reprojectSourceTexelCamera(ctx, sx, sy, depthVal) {
    const { prevFromCurClip, curSub, prevSub, jCur, jPrev } = ctx;
    if (!Number.isFinite(depthVal) || depthVal <= 1e-7) {
      return {
        px: sx + (jCur[0] - jPrev[0]),
        py: sy + (jCur[1] - jPrev[1]),
        valid: true,
        isSky: true,
      };
    }
    const uVp = (sx + 0.5 + jCur[0] - curSub.vx) / Math.max(1, curSub.vw);
    const vVp = (sy + 0.5 + jCur[1] - curSub.vy) / Math.max(1, curSub.vh);
    const ndcX = uVp * 2.0 - 1.0;
    const ndcY = vVp * 2.0 - 1.0;
    const ndcZ = depthVal;
    const m = prevFromCurClip;
    const cx = m[0] * ndcX + m[4] * ndcY + m[8] * ndcZ + m[12];
    const cy = m[1] * ndcX + m[5] * ndcY + m[9] * ndcZ + m[13];
    const cw = m[3] * ndcX + m[7] * ndcY + m[11] * ndcZ + m[15];
    if (!Number.isFinite(cw) || Math.abs(cw) < 1e-9) {
      return { px: sx, py: sy, valid: false, isSky: false };
    }
    const pNdcX = cx / cw;
    const pNdcY = cy / cw;
    const px = prevSub.vx + (pNdcX * 0.5 + 0.5) * prevSub.vw - 0.5 - jPrev[0];
    const py = prevSub.vy + (pNdcY * 0.5 + 0.5) * prevSub.vh - 0.5 - jPrev[1];
    return { px, py, valid: Number.isFinite(px) && Number.isFinite(py), isSky: false };
  }

  function bilinearSampleRgb(tensor, x, y, outRgb) {
    const w = tensor.width;
    const h = tensor.height;
    const ch = tensor.channels;
    if (x < -0.5 || y < -0.5 || x > w - 0.5 || y > h - 0.5) {
      return false;
    }
    const cx = Math.min(w - 1.0001, Math.max(0, x));
    const cy = Math.min(h - 1.0001, Math.max(0, y));
    const x0 = Math.floor(cx);
    const y0 = Math.floor(cy);
    const x1 = Math.min(w - 1, x0 + 1);
    const y1 = Math.min(h - 1, y0 + 1);
    const fx = cx - x0;
    const fy = cy - y0;
    const i00 = (y0 * w + x0) * ch;
    const i10 = (y0 * w + x1) * ch;
    const i01 = (y1 * w + x0) * ch;
    const i11 = (y1 * w + x1) * ch;
    const d = tensor.data;
    const w00 = (1 - fx) * (1 - fy);
    const w10 = fx * (1 - fy);
    const w01 = (1 - fx) * fy;
    const w11 = fx * fy;
    outRgb[0] = d[i00] * w00 + d[i10] * w10 + d[i01] * w01 + d[i11] * w11;
    outRgb[1] = d[i00 + 1] * w00 + d[i10 + 1] * w10 + d[i01 + 1] * w01 + d[i11 + 1] * w11;
    outRgb[2] = d[i00 + 2] * w00 + d[i10 + 2] * w10 + d[i01 + 2] * w01 + d[i11 + 2] * w11;
    return true;
  }

  function renderDevLayerFrame(sourceId, timelineIdx, layer) {
    const entry = getTimelineEntry(timelineIdx);
    const dm = state.devManifests.get(sourceId);
    if (!dm) {
      return {
        canvas: null,
        missingReason: "No dev bundle for this run (re-run taa_harness with --dev)",
        statsText: "no dev data",
      };
    }
    const curRec = getDevFrameRecord(sourceId, entry.devKey);
    if (!curRec) {
      return {
        canvas: null,
        missingReason: `Frame ${entry.devKey} was not captured in dev bundle`,
        statsText: `${entry.label} not captured`,
      };
    }

    const isOutputBuf = layer === "dev_output_hdr";
    const sub = getDevBufferSubrect(curRec, isOutputBuf);
    const cropX = state.devShowPadding ? 0 : sub.vx;
    const cropY = state.devShowPadding ? 0 : sub.vy;
    const cropW = state.devShowPadding ? sub.texW : sub.vw;
    const cropH = state.devShowPadding ? sub.texH : sub.vh;

    const cacheKey = [
      "dev",
      sourceId,
      entry.devKey,
      layer,
      state.devShowPadding ? "pad" : "crop",
      state.devEv.toFixed(2),
      state.devCurve,
      state.devShowNan ? "nan1" : "nan0",
      state.devDepthMode,
      state.devDepthCmap,
      state.devMvScalePx,
      state.devWarpSource,
      state.devWarpGain,
    ].join("|");

    if (state.processedCanvasCache.has(cacheKey)) {
      return state.processedCanvasCache.get(cacheKey);
    }

    const activeRect = state.devShowPadding
      ? { vx: sub.vx, vy: sub.vy, vw: sub.vw, vh: sub.vh, texW: sub.texW, texH: sub.texH }
      : null;

    let resObj = null;

    if (layer === "dev_color" || layer === "dev_output_hdr") {
      const bufName = layer === "dev_output_hdr" ? "output_hdr" : "color";
      const { tensor, pending } = getDevTensor(sourceId, entry.devKey, bufName);
      if (pending) return { canvas: null, pending: true, statsText: `loading ${bufName}.npy...` };
      if (!tensor) {
        return {
          canvas: null,
          missingReason: `Buffer '${bufName}' not recorded for ${entry.devKey}`,
          statsText: `no ${bufName}`,
        };
      }
      const w = Math.min(cropW, tensor.width - cropX);
      const h = Math.min(cropH, tensor.height - cropY);
      const outCanvas = document.createElement("canvas");
      outCanvas.width = w;
      outCanvas.height = h;
      const outCtx = outCanvas.getContext("2d");
      const outImg = outCtx.createImageData(w, h);
      const dst = outImg.data;
      const d = tensor.data;
      const ch = tensor.channels;
      const tw = tensor.width;
      const expMult = Math.pow(2.0, state.devEv);
      const curve = state.devCurve;
      const showNan = state.devShowNan;
      let nonFiniteCount = 0;
      let maxVal = 0;

      for (let y = 0; y < h; y++) {
        const sy = cropY + y;
        for (let x = 0; x < w; x++) {
          const sx = cropX + x;
          const si = (sy * tw + sx) * ch;
          const di = (y * w + x) * 4;
          const r = d[si];
          const g = ch > 1 ? d[si + 1] : r;
          const b = ch > 2 ? d[si + 2] : r;
          if (!Number.isFinite(r) || !Number.isFinite(g) || !Number.isFinite(b)) {
            nonFiniteCount++;
            if (showNan) {
              dst[di] = 255;
              dst[di + 1] = 0;
              dst[di + 2] = 255;
              dst[di + 3] = 255;
              continue;
            }
          } else {
            if (r > maxVal) maxVal = r;
            if (g > maxVal) maxVal = g;
            if (b > maxVal) maxVal = b;
          }
          dst[di] = toneMapHdrChannel(r, expMult, curve);
          dst[di + 1] = toneMapHdrChannel(g, expMult, curve);
          dst[di + 2] = toneMapHdrChannel(b, expMult, curve);
          dst[di + 3] = 255;
        }
      }
      outCtx.putImageData(outImg, 0, 0);
      const evSign = state.devEv >= 0 ? "+" : "";
      const warnText = nonFiniteCount > 0 ? ` | ${nonFiniteCount} NaN/Inf!` : "";
      resObj = {
        canvas: outCanvas,
        statsText: `${w}x${h} EV ${evSign}${state.devEv.toFixed(1)} max ${maxVal.toFixed(2)}${warnText}`,
        warn: nonFiniteCount > 0,
        activeRect,
      };
    } else if (layer === "dev_depth") {
      const { tensor, pending } = getDevTensor(sourceId, entry.devKey, "depth");
      if (pending) return { canvas: null, pending: true, statsText: "loading depth.npy..." };
      if (!tensor) {
        return { canvas: null, missingReason: "No depth buffer recorded", statsText: "no depth" };
      }
      const w = Math.min(cropW, tensor.width - cropX);
      const h = Math.min(cropH, tensor.height - cropY);
      const outCanvas = document.createElement("canvas");
      outCanvas.width = w;
      outCanvas.height = h;
      const outCtx = outCanvas.getContext("2d");
      const outImg = outCtx.createImageData(w, h);
      const dst = outImg.data;
      const d = tensor.data;
      const tw = tensor.width;
      const proj = curRec.matrices?.projection;
      const mode = state.devDepthMode;
      const useInferno = state.devDepthCmap === "inferno";

      const samples = [];
      let minZ = Infinity;
      let maxZ = -Infinity;
      let nonFinite = 0;
      const stride = Math.max(1, Math.floor(Math.sqrt((w * h) / 4096)));
      for (let y = 0; y < h; y += stride) {
        const sy = cropY + y;
        for (let x = 0; x < w; x += stride) {
          const z = d[sy * tw + (cropX + x)];
          if (!Number.isFinite(z)) continue;
          if (z > 1e-7) {
            if (z < minZ) minZ = z;
            if (z > maxZ) maxZ = z;
            if (mode === "log_view_z") {
              const vz = reconstructViewDistance(z, proj);
              if (Number.isFinite(vz) && vz > 0) samples.push(Math.log2(vz));
            } else {
              samples.push(Math.log2(z));
            }
          }
        }
      }
      samples.sort((a, b) => a - b);
      const pLo = samples.length > 0 ? sortedPercentile(samples, 0.02) : -12;
      const pHi = samples.length > 0 ? sortedPercentile(samples, 0.98) : 0;
      const span = Math.max(1e-4, pHi - pLo);

      for (let y = 0; y < h; y++) {
        const sy = cropY + y;
        for (let x = 0; x < w; x++) {
          const z = d[sy * tw + (cropX + x)];
          const di = (y * w + x) * 4;
          if (!Number.isFinite(z)) {
            nonFinite++;
            dst[di] = 255;
            dst[di + 1] = 0;
            dst[di + 2] = 255;
            dst[di + 3] = 255;
            continue;
          }
          if (z <= 1e-7 && mode !== "raw") {
            dst[di] = 8;
            dst[di + 1] = 10;
            dst[di + 2] = 16;
            dst[di + 3] = 255;
            continue;
          }
          let t = 0;
          if (mode === "raw") {
            t = Math.min(1, Math.max(0, z));
          } else if (mode === "log_view_z") {
            const vz = reconstructViewDistance(z, proj);
            t = Number.isFinite(vz) && vz > 0 ? 1.0 - (Math.log2(vz) - pLo) / span : 0;
          } else {
            t = (Math.log2(z) - pLo) / span;
          }
          t = Math.min(1, Math.max(0, t));
          const idx = Math.min(255, Math.max(0, Math.round(t * 255)));
          if (useInferno) {
            dst[di] = INFERNO_LUT[idx * 3];
            dst[di + 1] = INFERNO_LUT[idx * 3 + 1];
            dst[di + 2] = INFERNO_LUT[idx * 3 + 2];
          } else {
            dst[di] = idx;
            dst[di + 1] = idx;
            dst[di + 2] = idx;
          }
          dst[di + 3] = 255;
        }
      }
      outCtx.putImageData(outImg, 0, 0);
      const zRange = Number.isFinite(minZ) ? `z [${minZ.toFixed(4)}..${maxZ.toFixed(4)}]` : "all sky";
      resObj = {
        canvas: outCanvas,
        statsText: `${w}x${h} ${zRange}${nonFinite > 0 ? ` | ${nonFinite} NaN!` : ""}`,
        warn: nonFinite > 0,
        activeRect,
      };
    } else if (layer === "dev_mv") {
      const { tensor, pending } = getDevTensor(sourceId, entry.devKey, "mv");
      if (pending) return { canvas: null, pending: true, statsText: "loading mv.npy..." };
      if (!tensor) {
        return {
          canvas: null,
          missingReason: `No motion vectors active on ${entry.devKey} (has_motion_vectors=${Boolean(
            curRec.dispatch?.has_motion_vectors
          )})`,
          statsText: "no MVs on frame",
        };
      }
      const w = Math.min(cropW, tensor.width - cropX);
      const h = Math.min(cropH, tensor.height - cropY);
      const outCanvas = document.createElement("canvas");
      outCanvas.width = w;
      outCanvas.height = h;
      const outCtx = outCanvas.getContext("2d");
      const outImg = outCtx.createImageData(w, h);
      const dst = outImg.data;
      const d = tensor.data;
      const tw = tensor.width;
      const ch = tensor.channels;
      const mvScale = curRec.dispatch?.motion_vector_scale || [-tw, -tensor.height];
      const maxPxScale = Math.max(0.5, state.devMvScalePx);
      let maxMagPx = 0;
      let invalidCount = 0;
      let nonFinite = 0;

      for (let y = 0; y < h; y++) {
        const sy = cropY + y;
        for (let x = 0; x < w; x++) {
          const sx = cropX + x;
          const si = (sy * tw + sx) * ch;
          const di = (y * w + x) * 4;
          const u = d[si];
          const v = ch > 1 ? d[si + 1] : 0;
          if (!Number.isFinite(u) || !Number.isFinite(v)) {
            nonFinite++;
            dst[di] = 255;
            dst[di + 1] = 0;
            dst[di + 2] = 255;
            dst[di + 3] = 255;
            continue;
          }
          if (Math.abs(u) >= 1.0 || Math.abs(v) >= 1.0) {
            invalidCount++;
            dst[di] = 160;
            dst[di + 1] = 32;
            dst[di + 2] = 110;
            dst[di + 3] = 255;
            continue;
          }
          const dx = u * mvScale[0];
          const dy = v * mvScale[1];
          const mag = Math.hypot(dx, dy);
          if (mag > maxMagPx) maxMagPx = mag;
          if (mag < 1e-4) {
            dst[di] = 14;
            dst[di + 1] = 17;
            dst[di + 2] = 24;
            dst[di + 3] = 255;
          } else {
            const hue = (Math.atan2(dy, dx) / (2 * Math.PI) + 1) % 1;
            const norm = Math.min(1.0, mag / maxPxScale);
            const [r, g, b] = hsvToRgbBytes(hue, 0.9, 0.25 + 0.75 * norm);
            dst[di] = r;
            dst[di + 1] = g;
            dst[di + 2] = b;
            dst[di + 3] = 255;
          }
        }
      }
      outCtx.putImageData(outImg, 0, 0);
      const invNote = invalidCount > 0 ? ` | ${invalidCount} inv` : "";
      resObj = {
        canvas: outCanvas,
        statsText: `MV max ${maxMagPx.toFixed(2)}px${invNote}${nonFinite > 0 ? ` | ${nonFinite} NaN!` : ""}`,
        warn: nonFinite > 0,
        activeRect,
        mvOverlay: { tensor, cropX, cropY, cropW: w, cropH: h, mvScale },
      };
    } else if (layer === "dev_warp_mv" || layer === "dev_warp_cam" || layer === "dev_warp_err") {
      const prevRec = getPreviousDevFrameRecord(sourceId, entry.devKey);
      if (!prevRec) {
        return {
          canvas: null,
          missingReason: `No previous frame (k-1) captured before ${entry.devKey}`,
          statsText: "need k-1 frame",
        };
      }
      const useMv = layer === "dev_warp_mv" || (layer === "dev_warp_err" && state.devWarpSource === "mv");
      const curColorRes = getDevTensor(sourceId, entry.devKey, "color");
      const prevColorRes = getDevTensor(sourceId, prevRec.key, "color");
      const depthRes = getDevTensor(sourceId, entry.devKey, "depth");
      const mvRes = useMv && curRec.files?.mv?.npy ? getDevTensor(sourceId, entry.devKey, "mv") : { tensor: null, pending: false };

      if (curColorRes.pending || prevColorRes.pending || depthRes.pending || mvRes.pending) {
        return { canvas: null, pending: true, statsText: "loading k-1/k tensors..." };
      }
      if (!curColorRes.tensor || !prevColorRes.tensor) {
        return { canvas: null, missingReason: "Missing color.npy for k or k-1", statsText: "missing color" };
      }

      const curColor = curColorRes.tensor;
      const prevColor = prevColorRes.tensor;
      const depthT = depthRes.tensor;
      const mvT = mvRes.tensor;
      const reprojCtx = buildReprojectionContext(curRec, prevRec);
      const jCur = curRec.dispatch?.jitter || [0, 0];
      const jPrev = prevRec.dispatch?.jitter || [0, 0];
      const djx = jCur[0] - jPrev[0];
      const djy = jCur[1] - jPrev[1];
      const mvScale = curRec.dispatch?.motion_vector_scale || [-curColor.width, -curColor.height];

      const w = Math.min(cropW, curColor.width - cropX);
      const h = Math.min(cropH, curColor.height - cropY);
      const outCanvas = document.createElement("canvas");
      outCanvas.width = w;
      outCanvas.height = h;
      const outCtx = outCanvas.getContext("2d");
      const outImg = outCtx.createImageData(w, h);
      const dst = outImg.data;
      const expMult = Math.pow(2.0, state.devEv);
      const curve = state.devCurve;
      const gain = state.devWarpGain;
      const sampleRgb = [0, 0, 0];
      let sqErrSum = 0;
      let validCount = 0;
      let oobCount = 0;

      for (let y = 0; y < h; y++) {
        const sy = cropY + y;
        for (let x = 0; x < w; x++) {
          const sx = cropX + x;
          const di = (y * w + x) * 4;
          const z = depthT ? depthT.data[sy * depthT.width + sx] : 0;

          let prevX = sx + djx;
          let prevY = sy + djy;
          let valid = true;

          if (useMv && mvT) {
            const mi = (sy * mvT.width + sx) * mvT.channels;
            const u = mvT.data[mi];
            const v = mvT.data[mi + 1];
            if (!Number.isFinite(u) || !Number.isFinite(v) || Math.abs(u) >= 1.0 || Math.abs(v) >= 1.0) {
              valid = false;
            } else if (reprojCtx) {
              const camR = reprojectSourceTexelCamera(reprojCtx, sx, sy, z);
              prevX = camR.px + u * mvScale[0];
              prevY = camR.py + v * mvScale[1];
              valid = camR.valid;
            } else {
              prevX = sx + u * mvScale[0] + djx;
              prevY = sy + v * mvScale[1] + djy;
            }
          } else if (reprojCtx) {
            const camR = reprojectSourceTexelCamera(reprojCtx, sx, sy, z);
            prevX = camR.px;
            prevY = camR.py;
            valid = camR.valid;
          }

          const sampled = valid && bilinearSampleRgb(prevColor, prevX, prevY, sampleRgb);
          if (!sampled) {
            oobCount++;
            dst[di] = 48;
            dst[di + 1] = 16;
            dst[di + 2] = 64;
            dst[di + 3] = 255;
            continue;
          }

          if (layer === "dev_warp_err") {
            const ci = (sy * curColor.width + sx) * curColor.channels;
            const wr = Math.max(0, sampleRgb[0] * expMult);
            const wg = Math.max(0, sampleRgb[1] * expMult);
            const wb = Math.max(0, sampleRgb[2] * expMult);
            const cr = Math.max(0, curColor.data[ci] * expMult);
            const cg = Math.max(0, curColor.data[ci + 1] * expMult);
            const cb = Math.max(0, curColor.data[ci + 2] * expMult);
            const dr = wr / (1 + wr) - cr / (1 + cr);
            const dg = wg / (1 + wg) - cg / (1 + cg);
            const db = wb / (1 + wb) - cb / (1 + cb);
            const rmse = Math.sqrt((dr * dr + dg * dg + db * db) / 3.0);
            sqErrSum += rmse * rmse;
            validCount++;
            const norm = Math.min(1.0, rmse * gain);
            const lutIdx = Math.min(255, Math.max(0, Math.round(norm * 255))) * 3;
            dst[di] = INFERNO_LUT[lutIdx];
            dst[di + 1] = INFERNO_LUT[lutIdx + 1];
            dst[di + 2] = INFERNO_LUT[lutIdx + 2];
            dst[di + 3] = 255;
          } else {
            dst[di] = toneMapHdrChannel(sampleRgb[0], expMult, curve);
            dst[di + 1] = toneMapHdrChannel(sampleRgb[1], expMult, curve);
            dst[di + 2] = toneMapHdrChannel(sampleRgb[2], expMult, curve);
            dst[di + 3] = 255;
            validCount++;
          }
        }
      }
      outCtx.putImageData(outImg, 0, 0);
      const srcTag = useMv ? (mvT ? "MV" : "Cam(no MV)") : "Cam+Depth";
      if (layer === "dev_warp_err") {
        const rms = validCount > 0 ? Math.sqrt(sqErrSum / validCount) : 0;
        resObj = {
          canvas: outCanvas,
          statsText: `Warp[${srcTag}] ${prevRec.key}->${entry.devKey} RMSE ${rms.toFixed(4)}`,
          activeRect,
        };
      } else {
        const oobPct = w * h > 0 ? ((oobCount / (w * h)) * 100).toFixed(1) : "0.0";
        resObj = {
          canvas: outCanvas,
          statsText: `${prevRec.key}->${entry.devKey} (${srcTag}, ${oobPct}% OOB)`,
          activeRect,
        };
      }
    }

    if (resObj && resObj.canvas) {
      if (state.processedCanvasCache.size > 96) {
        const oldest = state.processedCanvasCache.keys().next().value;
        state.processedCanvasCache.delete(oldest);
      }
      state.processedCanvasCache.set(cacheKey, resObj);
    }
    return resObj;
  }

  // Synthesize displayable offscreen canvas for (sourceId, timelineIdx) under current/override layer
  function getProcessedSourceFrame(sourceId, timelineIdx, layerOverride) {
    const activeLayer = layerOverride || state.layer;

    if (activeLayer === "reference") {
      const capIdx = getCaptureIndexForTimeline(timelineIdx);
      const refCap = getCaptureEntry(REF_SOURCE_ID, capIdx);
      if (!refCap) {
        return {
          canvas: null,
          missingReason:
            capIdx < 0
              ? "Warmup frame (no ground truth reference PNG — inspect Dev inputs)"
              : "No reference frame PNG dumped",
          statsText: capIdx < 0 ? "warmup frame" : "no ref PNG",
        };
      }
      return { canvas: refCap.img, statsText: "reference" };
    }

    if (isDevLayer(activeLayer)) {
      if (sourceId === REF_SOURCE_ID) {
        const capIdx = getCaptureIndexForTimeline(timelineIdx);
        const refCap = getCaptureEntry(REF_SOURCE_ID, capIdx);
        return refCap
          ? { canvas: refCap.img, statsText: "reference (no dev buffers)" }
          : { canvas: null, missingReason: "Reference has no dev buffers", statsText: "reference" };
      }
      return renderDevLayerFrame(sourceId, timelineIdx, activeLayer);
    }

    const capIdx = getCaptureIndexForTimeline(timelineIdx);
    if (capIdx < 0) {
      return {
        canvas: null,
        missingReason: "Warmup frame (no tonemapped capture PNG — select a Dev layer or Pipeline layout)",
        statsText: "warmup frame",
      };
    }

    const cap = getCaptureEntry(sourceId, capIdx);
    if (!cap) return null;

    if (activeLayer === "capture" || sourceId === state.compareRefId) {
      if (activeLayer === "diff_png" && sourceId !== REF_SOURCE_ID) {
        const diffEnt = getDiffEntry(sourceId, capIdx);
        if (diffEnt) return { canvas: diffEnt.img, statsText: "diff PNG" };
      }
      if (activeLayer === "capture") {
        return { canvas: cap.img, statsText: "" };
      }
      if (sourceId === REF_SOURCE_ID && activeLayer !== "capture") {
        return { canvas: cap.img, statsText: "reference" };
      }
    }

    if (activeLayer === "diff_png") {
      const diffEnt = getDiffEntry(sourceId, capIdx);
      return diffEnt ? { canvas: diffEnt.img, statsText: "diff PNG" } : { canvas: cap.img, statsText: "no diff PNG" };
    }

    const cacheKey = [
      sourceId,
      capIdx,
      activeLayer,
      state.compareRefId,
      state.errorMode,
      state.flickerMode,
      state.threshold.toFixed(4),
      state.gain,
      state.maskMode,
    ].join("|");

    if (state.processedCanvasCache.has(cacheKey)) {
      return state.processedCanvasCache.get(cacheKey);
    }

    const w = cap.width;
    const h = cap.height;
    const nPix = w * h;
    const outCanvas = document.createElement("canvas");
    outCanvas.width = w;
    outCanvas.height = h;
    const outCtx = outCanvas.getContext("2d");
    const outImg = outCtx.createImageData(w, h);
    const dst = outImg.data;
    const src = cap.rgba;
    const mask = state.maskBuffer;
    const gateMask = state.maskMode === "gate" && mask !== null;

    let statsText = "";

    if (activeLayer === "flicker") {
      const fMap = getFlickerMap(sourceId, state.flickerMode);
      if (!fMap) {
        return { canvas: cap.img, statsText: "need >=2 frames" };
      }
      const tau = state.threshold;
      const scale = state.gain * 8.0;
      let exceed = 0;
      let denom = 0;
      for (let p = 0; p < nPix; p++) {
        const off = p * 4;
        const allowed = !gateMask || mask[p] > 0;
        if (allowed) denom++;
        const s = allowed ? fMap.sigma[p] : 0;
        if (s > tau) {
          exceed++;
          const norm = Math.min(1.0, (s - tau) * scale);
          const ci = Math.min(255, Math.max(0, Math.round(norm * 255))) * 3;
          dst[off] = INFERNO_LUT[ci];
          dst[off + 1] = INFERNO_LUT[ci + 1];
          dst[off + 2] = INFERNO_LUT[ci + 2];
          dst[off + 3] = 255;
        } else {
          const dim = Math.round((0.2126 * src[off] + 0.7152 * src[off + 1] + 0.0722 * src[off + 2]) * 0.26);
          dst[off] = dim;
          dst[off + 1] = dim;
          dst[off + 2] = dim;
          dst[off + 3] = 255;
        }
      }
      const pct = denom > 0 ? ((exceed / denom) * 100).toFixed(1) : "0.0";
      statsText = `top1% ${fMap.top1Rms.toFixed(4)} | ${pct}% > tau`;
    } else {
      const ref = getCaptureEntry(state.compareRefId, capIdx);
      if (!ref || ref.width !== w || ref.height !== h) {
        return { canvas: cap.img, statsText: "no ref frame" };
      }
      const refRgba = ref.rgba;
      const tau = state.threshold;
      const gain = state.gain;
      let exceed = 0;
      let denom = 0;

      if (activeLayer === "heatmap") {
        for (let p = 0; p < nPix; p++) {
          const off = p * 4;
          const allowed = !gateMask || mask[p] > 0;
          if (allowed) denom++;
          let err = 0;
          if (allowed) {
            if (state.errorMode === "linear_rgb") {
              err = pixelRmseLinear(src, refRgba, off);
            } else if (state.errorMode === "linear_luma") {
              err = Math.abs(linearLumaAt(src, off) - linearLumaAt(refRgba, off));
            } else {
              const m = Math.max(
                Math.abs(src[off] - refRgba[off]),
                Math.abs(src[off + 1] - refRgba[off + 1]),
                Math.abs(src[off + 2] - refRgba[off + 2])
              );
              err = m / 255.0;
            }
          }
          if (err > tau) {
            exceed++;
            const norm = Math.min(1.0, (err - tau) * gain);
            const ci = Math.min(255, Math.max(0, Math.round(norm * 255))) * 3;
            dst[off] = INFERNO_LUT[ci];
            dst[off + 1] = INFERNO_LUT[ci + 1];
            dst[off + 2] = INFERNO_LUT[ci + 2];
            dst[off + 3] = 255;
          } else {
            const dim = Math.round((0.2126 * src[off] + 0.7152 * src[off + 1] + 0.0722 * src[off + 2]) * 0.26);
            dst[off] = dim;
            dst[off + 1] = dim;
            dst[off + 2] = dim;
            dst[off + 3] = 255;
          }
        }
        const pct = denom > 0 ? ((exceed / denom) * 100).toFixed(1) : "0.0";
        statsText = `${pct}% px > tau`;
      } else if (activeLayer === "signed") {
        for (let p = 0; p < nPix; p++) {
          const off = p * 4;
          const allowed = !gateMask || mask[p] > 0;
          if (allowed) denom++;
          const dy = allowed ? linearLumaAt(src, off) - linearLumaAt(refRgba, off) : 0;
          if (Math.abs(dy) > tau) {
            exceed++;
            const mag = Math.min(1.0, (Math.abs(dy) - tau) * gain);
            if (dy > 0) {
              dst[off] = Math.round(90 + 165 * mag);
              dst[off + 1] = Math.round(24 + 175 * Math.pow(mag, 1.6));
              dst[off + 2] = Math.round(28 * (1 - mag));
            } else {
              dst[off] = Math.round(20 * (1 - mag));
              dst[off + 1] = Math.round(70 + 165 * Math.pow(mag, 1.3));
              dst[off + 2] = Math.round(120 + 135 * mag);
            }
            dst[off + 3] = 255;
          } else {
            const dim = Math.round((0.2126 * src[off] + 0.7152 * src[off + 1] + 0.0722 * src[off + 2]) * 0.26);
            dst[off] = dim;
            dst[off + 1] = dim;
            dst[off + 2] = dim;
            dst[off + 3] = 255;
          }
        }
        const pct = denom > 0 ? ((exceed / denom) * 100).toFixed(1) : "0.0";
        statsText = `${pct}% |dY| > tau`;
      }
    }

    outCtx.putImageData(outImg, 0, 0);
    if (state.processedCanvasCache.size > 96) {
      const oldest = state.processedCanvasCache.keys().next().value;
      state.processedCanvasCache.delete(oldest);
    }
    const entry = { canvas: outCanvas, statsText };
    state.processedCanvasCache.set(cacheKey, entry);
    return entry;
  }

  // Compute viewport transform mapping image [0..W, 0..H] into canvas CSS pixels [0..cw, 0..ch]
  function computeViewRect(cw, ch, imgW, imgH) {
    const fitScale = Math.min(cw / imgW, ch / imgH) * 0.98;
    const scale = state.zoomMode === 0 ? fitScale : state.zoomMode;
    const drawW = imgW * scale;
    const drawH = imgH * scale;
    let ox = cw * 0.5 - state.centerX * drawW;
    let oy = ch * 0.5 - state.centerY * drawH;
    if (state.zoomMode === 0) {
      ox = (cw - drawW) * 0.5;
      oy = (ch - drawH) * 0.5;
    }
    return { ox, oy, drawW, drawH, scale };
  }

  function drawArrow(ctx, x0, y0, x1, y1, color, lineWidth) {
    const dx = x1 - x0;
    const dy = y1 - y0;
    const len = Math.hypot(dx, dy);
    if (len < 1.0) return;
    ctx.strokeStyle = color;
    ctx.fillStyle = color;
    ctx.lineWidth = lineWidth || 1.25;
    ctx.beginPath();
    ctx.moveTo(x0, y0);
    ctx.lineTo(x1, y1);
    ctx.stroke();
    const headLen = Math.min(6, Math.max(3, len * 0.35));
    const ang = Math.atan2(dy, dx);
    ctx.beginPath();
    ctx.moveTo(x1, y1);
    ctx.lineTo(x1 - headLen * Math.cos(ang - 0.5), y1 - headLen * Math.sin(ang - 0.5));
    ctx.lineTo(x1 - headLen * Math.cos(ang + 0.5), y1 - headLen * Math.sin(ang + 0.5));
    ctx.closePath();
    ctx.fill();
  }

  function mapOutputPixelToSourceTexel(outX, outY, sub, showPadding) {
    if (!sub) return null;
    if (showPadding) {
      const sx = Math.min(sub.texW - 1, Math.max(0, Math.floor(((outX + 0.5) / state.imageWidth) * sub.texW)));
      const sy = Math.min(sub.texH - 1, Math.max(0, Math.floor(((outY + 0.5) / state.imageHeight) * sub.texH)));
      return { sx, sy };
    }
    const sx = Math.min(
      sub.texW - 1,
      Math.max(0, sub.vx + Math.floor(((outX + 0.5) / state.imageWidth) * sub.vw))
    );
    const sy = Math.min(
      sub.texH - 1,
      Math.max(0, sub.vy + Math.floor(((outY + 0.5) / state.imageHeight) * sub.vh))
    );
    return { sx, sy };
  }

  function getPixelDevVectors(sourceId, timelineIdx, outX, outY) {
    const dm = state.devManifests.get(sourceId);
    if (!dm) return null;
    const entry = getTimelineEntry(timelineIdx);
    const curRec = getDevFrameRecord(sourceId, entry.devKey);
    if (!curRec) return null;
    const sub = getDevBufferSubrect(curRec, false);
    const mapped = mapOutputPixelToSourceTexel(outX, outY, sub, state.devShowPadding);
    if (!mapped) return null;

    const { sx, sy } = mapped;
    const prevRec = getPreviousDevFrameRecord(sourceId, entry.devKey);
    const depthRes = getDevTensor(sourceId, entry.devKey, "depth");
    const mvRes = curRec.files?.mv?.npy ? getDevTensor(sourceId, entry.devKey, "mv") : { tensor: null };

    const scaleOutX = state.imageWidth / Math.max(1, state.devShowPadding ? sub.texW : sub.vw);
    const scaleOutY = state.imageHeight / Math.max(1, state.devShowPadding ? sub.texH : sub.vh);

    let mvDxSrc = null;
    let mvDySrc = null;
    let mvInvalid = false;
    if (mvRes.tensor && sx < mvRes.tensor.width && sy < mvRes.tensor.height) {
      const mi = (sy * mvRes.tensor.width + sx) * mvRes.tensor.channels;
      const u = mvRes.tensor.data[mi];
      const v = mvRes.tensor.data[mi + 1];
      if (!Number.isFinite(u) || !Number.isFinite(v) || Math.abs(u) >= 1.0 || Math.abs(v) >= 1.0) {
        mvInvalid = true;
      } else {
        const mvScale = curRec.dispatch?.motion_vector_scale || [-mvRes.tensor.width, -mvRes.tensor.height];
        mvDxSrc = u * mvScale[0];
        mvDySrc = v * mvScale[1];
      }
    }

    let camDxSrc = null;
    let camDySrc = null;
    if (prevRec && depthRes.tensor && sx < depthRes.tensor.width && sy < depthRes.tensor.height) {
      const z = depthRes.tensor.data[sy * depthRes.tensor.width + sx];
      const reprojCtx = buildReprojectionContext(curRec, prevRec);
      if (reprojCtx) {
        const r = reprojectSourceTexelCamera(reprojCtx, sx, sy, z);
        if (r.valid) {
          camDxSrc = r.px - sx;
          camDySrc = r.py - sy;
        }
      }
    }

    return {
      sx,
      sy,
      mvDxSrc,
      mvDySrc,
      mvInvalid,
      mvDxOut: mvDxSrc !== null ? mvDxSrc * scaleOutX : null,
      mvDyOut: mvDySrc !== null ? mvDySrc * scaleOutY : null,
      camDxSrc,
      camDySrc,
      camDxOut: camDxSrc !== null ? camDxSrc * scaleOutX : null,
      camDyOut: camDySrc !== null ? camDySrc * scaleOutY : null,
    };
  }

  function drawTileOverlays(ctx, rect, sourceId, cw, ch, frameObj, effectiveLayer) {
    const imgW = state.imageWidth;
    const imgH = state.imageHeight;

    // GuardBand / padded Active Viewport boundary overlay when Show Padding is ON
    if (frameObj?.activeRect) {
      const ar = frameObj.activeRect;
      if (ar.vx !== 0 || ar.vy !== 0 || ar.vw !== ar.texW || ar.vh !== ar.texH) {
        const rx = rect.ox + (ar.vx / ar.texW) * rect.drawW;
        const ry = rect.oy + (ar.vy / ar.texH) * rect.drawH;
        const rw = (ar.vw / ar.texW) * rect.drawW;
        const rh = (ar.vh / ar.texH) * rect.drawH;
        ctx.save();
        ctx.strokeStyle = "#2ec4b6";
        ctx.lineWidth = 1.5;
        ctx.setLineDash([5, 3]);
        ctx.strokeRect(rx, ry, rw, rh);
        ctx.setLineDash([]);
        ctx.font = "10px ui-monospace, SFMono-Regular, Menlo, monospace";
        const lbl = `Active ${ar.vw}x${ar.vh} @(${ar.vx},${ar.vy}) / ${ar.texW}x${ar.texH}`;
        const tw = ctx.measureText(lbl).width + 8;
        ctx.fillStyle = "rgba(11, 14, 20, 0.82)";
        ctx.fillRect(rx + 2, Math.max(2, ry - 15), tw, 14);
        ctx.fillStyle = "#2ec4b6";
        ctx.fillText(lbl, rx + 6, Math.max(12, ry - 5));
        ctx.restore();
      }
    }

    // Motion Vector Quiver arrow field overlay
    if (effectiveLayer === "dev_mv" && state.devShowQuiver && frameObj?.mvOverlay) {
      const { tensor, cropX, cropY, cropW, cropH, mvScale } = frameObj.mvOverlay;
      const stepCss = 22;
      const stepSrcX = Math.max(2, Math.round((stepCss / Math.max(1, rect.drawW)) * cropW));
      const stepSrcY = Math.max(2, Math.round((stepCss / Math.max(1, rect.drawH)) * cropH));
      const pxToCssX = rect.drawW / Math.max(1, cropW);
      const pxToCssY = rect.drawH / Math.max(1, cropH);
      const d = tensor.data;
      const tw = tensor.width;
      const ch = tensor.channels;
      for (let y = Math.floor(stepSrcY / 2); y < cropH; y += stepSrcY) {
        const sy = cropY + y;
        const cy = rect.oy + ((y + 0.5) / cropH) * rect.drawH;
        if (cy < -12 || cy > ch + 12) continue;
        for (let x = Math.floor(stepSrcX / 2); x < cropW; x += stepSrcX) {
          const cx = rect.ox + ((x + 0.5) / cropW) * rect.drawW;
          if (cx < -12 || cx > cw + 12) continue;
          const sx = cropX + x;
          const mi = (sy * tw + sx) * ch;
          const u = d[mi];
          const v = d[mi + 1];
          if (!Number.isFinite(u) || !Number.isFinite(v) || Math.abs(u) >= 1.0 || Math.abs(v) >= 1.0) {
            continue;
          }
          const dx = u * mvScale[0];
          const dy = v * mvScale[1];
          if (Math.hypot(dx, dy) < 0.15) continue;
          const ex = cx + Math.max(-28, Math.min(28, dx * pxToCssX));
          const ey = cy + Math.max(-28, Math.min(28, dy * pxToCssY));
          drawArrow(ctx, cx, cy, ex, ey, "rgba(255, 255, 255, 0.85)", 1.1);
        }
      }
    }

    // Silhouette mask outline overlay
    if (state.maskMode === "outline" && state.maskBuffer && !frameObj?.activeRect) {
      const mask = state.maskBuffer;
      ctx.fillStyle = "rgba(61, 220, 151, 0.65)";
      const step = rect.scale < 1 ? 2 : 1;
      for (let y = 1; y < imgH - 1; y += step) {
        for (let x = 1; x < imgW - 1; x += step) {
          const p = y * imgW + x;
          if (mask[p] === 0) continue;
          if (mask[p - 1] === 0 || mask[p + 1] === 0 || mask[p - imgW] === 0 || mask[p + imgW] === 0) {
            const sx = rect.ox + x * rect.scale;
            const sy = rect.oy + y * rect.scale;
            ctx.fillRect(sx, sy, Math.max(1, rect.scale), Math.max(1, rect.scale));
          }
        }
      }
    }

    // Active / pinned pixel crosshair + MV / Cam reprojection arrows
    const targetPx = state.pinnedPixel || state.hoverPixel;
    if (targetPx) {
      const px = rect.ox + (targetPx.x + 0.5) * rect.scale;
      const py = rect.oy + (targetPx.y + 0.5) * rect.scale;
      const color = state.pinnedPixel ? "#ffd166" : "rgba(77, 163, 255, 0.85)";
      ctx.strokeStyle = color;
      ctx.lineWidth = 1;
      if (rect.scale >= 4) {
        ctx.strokeRect(
          rect.ox + targetPx.x * rect.scale,
          rect.oy + targetPx.y * rect.scale,
          rect.scale,
          rect.scale
        );
      } else {
        ctx.beginPath();
        ctx.moveTo(px - 8, py);
        ctx.lineTo(px - 2, py);
        ctx.moveTo(px + 2, py);
        ctx.lineTo(px + 8, py);
        ctx.moveTo(px, py - 8);
        ctx.lineTo(px, py - 2);
        ctx.moveTo(px, py + 2);
        ctx.lineTo(px, py + 8);
        ctx.stroke();
      }
      ctx.fillStyle = color;
      ctx.fillRect(px - 1, 0, 2, 4);
      ctx.fillRect(0, py - 1, 4, 2);

      const vecSrcId = sourceId !== REF_SOURCE_ID ? sourceId : getPrimaryDevSourceId();
      if (vecSrcId && state.devManifests.has(vecSrcId)) {
        const vec = getPixelDevVectors(vecSrcId, state.frameIndex, targetPx.x, targetPx.y);
        if (vec) {
          if (vec.camDxOut !== null && Math.hypot(vec.camDxOut, vec.camDyOut) > 0.05) {
            drawArrow(
              ctx,
              px,
              py,
              px + vec.camDxOut * rect.scale,
              py + vec.camDyOut * rect.scale,
              "#ffd166",
              1.6
            );
          }
          if (vec.mvDxOut !== null && Math.hypot(vec.mvDxOut, vec.mvDyOut) > 0.05) {
            drawArrow(
              ctx,
              px,
              py,
              px + vec.mvDxOut * rect.scale,
              py + vec.mvDyOut * rect.scale,
              "#2ec4b6",
              1.8
            );
          }
        }
      }
    }
  }

  function renderTile(tile) {
    const canvas = tile.canvas;
    const dpr = window.devicePixelRatio || 1;
    const cssW = canvas.clientWidth;
    const cssH = canvas.clientHeight;
    if (cssW <= 0 || cssH <= 0) return;
    const targetW = Math.round(cssW * dpr);
    const targetH = Math.round(cssH * dpr);
    if (canvas.width !== targetW || canvas.height !== targetH) {
      canvas.width = targetW;
      canvas.height = targetH;
    }

    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = "#07090d";
    ctx.fillRect(0, 0, cssW, cssH);
    ctx.imageSmoothingEnabled = false;

    const imgW = state.imageWidth;
    const imgH = state.imageHeight;
    const rect = computeViewRect(cssW, cssH, imgW, imgH);
    const effectiveLayer = tile.forcedLayer || state.layer;

    tile.badgeEl.classList.remove("tile-badge-warn");

    if (tile.mode === "split") {
      const frameA = getProcessedSourceFrame(tile.sourceId, state.frameIndex, effectiveLayer);
      const frameB = getProcessedSourceFrame(tile.sourceIdB, state.frameIndex, effectiveLayer);
      if ((!frameA || !frameA.canvas) && (!frameB || !frameB.canvas)) {
        drawMissingFrameMessage(ctx, cssW, cssH, frameA?.missingReason || frameB?.missingReason);
        tile.badgeEl.textContent = frameA?.statsText || frameB?.statsText || "no frame dump";
        return;
      }

      const splitPos = state.splitVertical ? cssW * state.splitRatio : cssH * state.splitRatio;

      if (frameA && frameA.canvas) {
        ctx.save();
        ctx.beginPath();
        if (state.splitVertical) {
          ctx.rect(0, 0, splitPos, cssH);
        } else {
          ctx.rect(0, 0, cssW, splitPos);
        }
        ctx.clip();
        ctx.drawImage(frameA.canvas, rect.ox, rect.oy, rect.drawW, rect.drawH);
        drawTileOverlays(ctx, rect, tile.sourceId, cssW, cssH, frameA, effectiveLayer);
        ctx.restore();
      }

      if (frameB && frameB.canvas) {
        ctx.save();
        ctx.beginPath();
        if (state.splitVertical) {
          ctx.rect(splitPos, 0, cssW - splitPos, cssH);
        } else {
          ctx.rect(0, splitPos, cssW, cssH - splitPos);
        }
        ctx.clip();
        ctx.drawImage(frameB.canvas, rect.ox, rect.oy, rect.drawW, rect.drawH);
        drawTileOverlays(ctx, rect, tile.sourceIdB, cssW, cssH, frameB, effectiveLayer);
        ctx.restore();
      }

      ctx.strokeStyle = "#4da3ff";
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      if (state.splitVertical) {
        ctx.moveTo(splitPos, 0);
        ctx.lineTo(splitPos, cssH);
      } else {
        ctx.moveTo(0, splitPos);
        ctx.lineTo(cssW, splitPos);
      }
      ctx.stroke();

      drawCornerPill(ctx, 8, 8, `A: ${getSourceLabel(tile.sourceId)}`, getRunColor(tile.sourceId));
      const bLabel = `B: ${getSourceLabel(tile.sourceIdB)}`;
      const bWidth = ctx.measureText(bLabel).width + 20;
      drawCornerPill(
        ctx,
        state.splitVertical ? Math.max(splitPos + 8, cssW - bWidth - 8) : 8,
        state.splitVertical ? 8 : Math.max(splitPos + 8, cssH - 28),
        bLabel,
        getRunColor(tile.sourceIdB)
      );

      const statParts = [];
      if (frameA && frameA.statsText) statParts.push(`A: ${frameA.statsText}`);
      if (frameB && frameB.statsText) statParts.push(`B: ${frameB.statsText}`);
      tile.badgeEl.textContent = statParts.join("  |  ") || `${imgW}x${imgH}`;
      if (frameA?.warn || frameB?.warn) tile.badgeEl.classList.add("tile-badge-warn");
      return;
    }

    const frame = getProcessedSourceFrame(tile.sourceId, state.frameIndex, effectiveLayer);
    if (!frame || !frame.canvas) {
      const msg = frame?.pending
        ? frame.statsText || "Loading .npy tensor..."
        : frame?.missingReason || "No frame PNGs dumped for this scenario (pass -d <dir> to taa_harness)";
      drawMissingFrameMessage(ctx, cssW, cssH, msg);
      tile.badgeEl.textContent = frame?.statsText || "metrics only (run with -d to inspect frames)";
      return;
    }

    ctx.drawImage(frame.canvas, rect.ox, rect.oy, rect.drawW, rect.drawH);
    drawTileOverlays(ctx, rect, tile.sourceId, cssW, cssH, frame, effectiveLayer);

    const capIdx = getCaptureIndexForTimeline(state.frameIndex);
    const scMetric =
      !isDevLayer(effectiveLayer) && capIdx >= 0 ? getFrameScalarReadout(tile.sourceId, capIdx) : "";
    const parts = [];
    if (frame.statsText) parts.push(frame.statsText);
    if (scMetric) parts.push(scMetric);
    tile.badgeEl.textContent = parts.join("  |  ") || `${imgW}x${imgH}`;
    if (frame.warn) tile.badgeEl.classList.add("tile-badge-warn");
  }

  function drawCornerPill(ctx, x, y, text, dotColor) {
    ctx.font = "600 11px -apple-system, BlinkMacSystemFont, sans-serif";
    const w = ctx.measureText(text).width + 22;
    ctx.fillStyle = "rgba(11, 14, 20, 0.82)";
    ctx.fillRect(x, y, w, 20);
    ctx.strokeStyle = "#283347";
    ctx.lineWidth = 1;
    ctx.strokeRect(x, y, w, 20);
    ctx.fillStyle = dotColor;
    ctx.beginPath();
    ctx.arc(x + 9, y + 10, 3.5, 0, Math.PI * 2);
    ctx.fill();
    ctx.fillStyle = "#e6edf7";
    ctx.fillText(text, x + 17, y + 14);
  }

  function drawMissingFrameMessage(ctx, cw, ch, customMessage) {
    ctx.fillStyle = "#6f7f99";
    ctx.font = "11px ui-monospace, SFMono-Regular, Menlo, monospace";
    ctx.textAlign = "center";
    ctx.fillText(
      customMessage || "No frame PNGs dumped for this scenario (pass -d <dir> to taa_harness)",
      cw * 0.5,
      ch * 0.5
    );
    ctx.textAlign = "left";
  }

  function getFrameScalarReadout(sourceId, frameIdx) {
    if (sourceId === REF_SOURCE_ID) return "ground truth";
    const run = state.runsById.get(sourceId);
    const sc = getScenarioEntry(run, state.selectedScenarioKey);
    if (!sc || !sc.series) return "";
    const arr = sc.series[state.chartMetric];
    if (Array.isArray(arr) && frameIdx < arr.length && typeof arr[frameIdx] === "number") {
      return `${state.chartMetric}: ${arr[frameIdx].toFixed(4)}`;
    }
    return "";
  }

  const PIPELINE_SLOT6_LABELS = {
    heatmap: "Error Heatmap",
    dev_warp_err: "Warp Residual",
    signed: "Signed Bias",
    reference: "Ground Truth Ref",
  };

  // Build / rebuild synchronized viewport tiles
  function rebuildTiles() {
    const container = document.getElementById("tiles-container");
    state.tileViews = [];

    const sources = [];
    if (state.layout === "pipeline") {
      const sid =
        (state.pipelineSourceId && state.devManifests.has(state.pipelineSourceId)
          ? state.pipelineSourceId
          : getPrimaryDevSourceId()) ||
        state.runs[0]?.id ||
        REF_SOURCE_ID;
      const slot6Layer = state.pipelineSlot6 || "heatmap";
      const slot6Title = PIPELINE_SLOT6_LABELS[slot6Layer] || slot6Layer;
      const pipeSpecs = [
        { title: "1. Input HDR Color", forcedLayer: "dev_color", dot: "#4da3ff" },
        { title: "2. Depth (Reversed-Z)", forcedLayer: "dev_depth", dot: "#c77dff" },
        { title: "3. Motion Vectors", forcedLayer: "dev_mv", dot: "#2ec4b6" },
        { title: "4. Pre-Tonemap HDR Out", forcedLayer: "dev_output_hdr", dot: "#3ddc97" },
        { title: "5. Rendered Capture", forcedLayer: "capture", dot: getRunColor(sid) },
        { title: `6. ${slot6Title}`, forcedLayer: slot6Layer, dot: "#ff5c77" },
      ];
      for (const ps of pipeSpecs) {
        sources.push({
          mode: "single",
          sourceId: ps.forcedLayer === "reference" ? REF_SOURCE_ID : sid,
          forcedLayer: ps.forcedLayer,
          titleOverride: ps.title,
          dotOverride: ps.dot,
        });
      }
    } else if (state.layout === "grid") {
      if (state.showReferenceInGrid && state.referenceBuffers.size > 0) {
        sources.push({ mode: "single", sourceId: REF_SOURCE_ID });
      }
      for (const r of state.runs) {
        if (state.enabledRunIds.has(r.id)) {
          sources.push({ mode: "single", sourceId: r.id });
        }
      }
      if (sources.length === 0 && state.runs.length > 0) {
        sources.push({ mode: "single", sourceId: state.runs[0].id });
      }
    } else if (state.layout === "split") {
      sources.push({
        mode: "split",
        sourceId: state.splitSourceA || state.runs[0]?.id || REF_SOURCE_ID,
        sourceIdB: state.splitSourceB || state.runs[1]?.id || REF_SOURCE_ID,
      });
    } else {
      sources.push({
        mode: "single",
        sourceId: state.flipSource || state.runs[0]?.id || REF_SOURCE_ID,
      });
    }

    container.classList.remove("tiles-cols-1", "tiles-cols-2", "tiles-cols-3");
    if (sources.length <= 1) {
      container.classList.add("tiles-cols-1");
    } else if (sources.length === 2 || sources.length === 4) {
      container.classList.add("tiles-cols-2");
    } else {
      container.classList.add("tiles-cols-3");
    }

    const nodes = [];
    for (const spec of sources) {
      const badgeEl = el("span", { className: "tile-badge", textContent: "" });
      const titleText =
        spec.titleOverride ||
        (spec.mode === "split"
          ? `${getSourceLabel(spec.sourceId)}  vs  ${getSourceLabel(spec.sourceIdB)}`
          : getSourceLabel(spec.sourceId));
      const dotColor = spec.dotOverride || getRunColor(spec.sourceId);
      const titleNode = el(
        "div",
        { className: "tile-title" },
        makeSwatchCanvas(dotColor, 9),
        el("span", { textContent: titleText })
      );
      const header = el("div", { className: "tile-header" }, titleNode, badgeEl);
      const canvas = el("canvas", { className: "tile-canvas" });
      const wrap = el("div", { className: "tile-canvas-wrap" }, canvas);
      const tileNode = el("div", { className: "tile" }, header, wrap);

      const tileObj = {
        mode: spec.mode,
        sourceId: spec.sourceId,
        sourceIdB: spec.sourceIdB || null,
        forcedLayer: spec.forcedLayer || null,
        canvas,
        badgeEl,
      };
      attachCanvasInteractions(tileObj);
      state.tileViews.push(tileObj);
      nodes.push(tileNode);
    }

    container.replaceChildren(...nodes);
  }

  function clientEventToImageCoords(canvas, clientX, clientY) {
    const bounds = canvas.getBoundingClientRect();
    const lx = clientX - bounds.left;
    const ly = clientY - bounds.top;
    const rect = computeViewRect(bounds.width, bounds.height, state.imageWidth, state.imageHeight);
    const ix = Math.floor((lx - rect.ox) / rect.scale);
    const iy = Math.floor((ly - rect.oy) / rect.scale);
    return { lx, ly, bounds, rect, ix, iy };
  }

  function attachCanvasInteractions(tileObj) {
    const canvas = tileObj.canvas;
    let draggingMode = null; // 'pan' | 'split'
    let moved = false;
    let startX = 0;
    let startY = 0;
    let startCenterX = 0.5;
    let startCenterY = 0.5;

    canvas.addEventListener("pointerdown", (ev) => {
      if (ev.button !== 0) return;
      canvas.setPointerCapture(ev.pointerId);
      const info = clientEventToImageCoords(canvas, ev.clientX, ev.clientY);
      moved = false;
      startX = ev.clientX;
      startY = ev.clientY;
      startCenterX = state.centerX;
      startCenterY = state.centerY;

      if (tileObj.mode === "split") {
        const splitPos = state.splitVertical
          ? info.bounds.width * state.splitRatio
          : info.bounds.height * state.splitRatio;
        const coord = state.splitVertical ? info.lx : info.ly;
        if (Math.abs(coord - splitPos) <= 10) {
          draggingMode = "split";
          return;
        }
      }
      draggingMode = "pan";
    });

    canvas.addEventListener("pointermove", (ev) => {
      const info = clientEventToImageCoords(canvas, ev.clientX, ev.clientY);
      if (info.ix >= 0 && info.ix < state.imageWidth && info.iy >= 0 && info.iy < state.imageHeight) {
        state.hoverPixel = { x: info.ix, y: info.iy };
      } else {
        state.hoverPixel = null;
      }

      if (draggingMode === "split") {
        moved = true;
        const raw = state.splitVertical
          ? info.lx / Math.max(1, info.bounds.width)
          : info.ly / Math.max(1, info.bounds.height);
        state.splitRatio = Math.min(0.97, Math.max(0.03, raw));
        renderAllViewports();
        return;
      }

      if (draggingMode === "pan") {
        const dx = ev.clientX - startX;
        const dy = ev.clientY - startY;
        if (Math.hypot(dx, dy) > 3) {
          moved = true;
          if (state.zoomMode === 0) {
            state.zoomMode = Math.max(1, Math.round(info.rect.scale * 10) / 10);
            syncZoomButtons();
          }
          state.centerX = Math.min(
            1.2,
            Math.max(-0.2, startCenterX - dx / Math.max(1, state.imageWidth * state.zoomMode))
          );
          state.centerY = Math.min(
            1.2,
            Math.max(-0.2, startCenterY - dy / Math.max(1, state.imageHeight * state.zoomMode))
          );
        }
      }

      renderAllViewports();
      renderInspector();
    });

    canvas.addEventListener("pointerup", (ev) => {
      if (draggingMode && !moved) {
        const info = clientEventToImageCoords(canvas, ev.clientX, ev.clientY);
        if (info.ix >= 0 && info.ix < state.imageWidth && info.iy >= 0 && info.iy < state.imageHeight) {
          if (
            state.pinnedPixel &&
            state.pinnedPixel.x === info.ix &&
            state.pinnedPixel.y === info.iy
          ) {
            state.pinnedPixel = null;
          } else {
            state.pinnedPixel = { x: info.ix, y: info.iy };
          }
        }
      }
      draggingMode = null;
      renderAllViewports();
      renderInspector();
    });

    canvas.addEventListener("pointerleave", () => {
      if (!draggingMode) {
        state.hoverPixel = null;
        renderAllViewports();
        renderInspector();
      }
    });

    canvas.addEventListener(
      "wheel",
      (ev) => {
        ev.preventDefault();
        const info = clientEventToImageCoords(canvas, ev.clientX, ev.clientY);
        const curScale = info.rect.scale;
        const normX = (info.lx - info.rect.ox) / Math.max(1, info.rect.drawW);
        const normY = (info.ly - info.rect.oy) / Math.max(1, info.rect.drawH);

        let nextZoom = curScale;
        if (ev.deltaY < 0) {
          nextZoom = ZOOM_STOPS.find((z) => z > curScale * 1.05) || ZOOM_STOPS[ZOOM_STOPS.length - 1];
        } else {
          for (let i = ZOOM_STOPS.length - 1; i >= 0; i--) {
            if (ZOOM_STOPS[i] < curScale * 0.95) {
              nextZoom = ZOOM_STOPS[i];
              break;
            }
          }
        }
        state.zoomMode = nextZoom;
        // Keep cursor anchored on the same image texel
        const newDrawW = state.imageWidth * nextZoom;
        const newDrawH = state.imageHeight * nextZoom;
        state.centerX = Math.min(1.2, Math.max(-0.2, normX + (info.bounds.width * 0.5 - info.lx) / newDrawW));
        state.centerY = Math.min(1.2, Math.max(-0.2, normY + (info.bounds.height * 0.5 - info.ly) / newDrawH));
        syncZoomButtons();
        renderAllViewports();
      },
      { passive: false }
    );
  }

  // Timeline Multi-Engine Per-Frame Chart
  function renderTimelineChart() {
    const canvas = document.getElementById("timeline-chart");
    const dpr = window.devicePixelRatio || 1;
    const cw = canvas.clientWidth;
    const ch = canvas.clientHeight;
    if (cw <= 0 || ch <= 0) return;
    if (canvas.width !== Math.round(cw * dpr) || canvas.height !== Math.round(ch * dpr)) {
      canvas.width = Math.round(cw * dpr);
      canvas.height = Math.round(ch * dpr);
    }
    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = "#0b0e14";
    ctx.fillRect(0, 0, cw, ch);

    const padL = 52;
    const padR = 14;
    const padT = 16;
    const padB = 20;
    const plotW = Math.max(10, cw - padL - padR);
    const plotH = Math.max(10, ch - padT - padB);

    const metric = state.chartMetric;
    const warmupOffset = getWarmupOffsetInTimeline();
    const seriesList = [];
    let maxCapLen = state.captureFrameCount;
    let minVal = Infinity;
    let maxVal = -Infinity;

    for (const r of state.runs) {
      if (!state.enabledRunIds.has(r.id) && state.runs.length > 1) continue;
      const sc = getScenarioEntry(r, state.selectedScenarioKey);
      if (!sc || !sc.series || !Array.isArray(sc.series[metric])) continue;
      const arr = sc.series[metric];
      maxCapLen = Math.max(maxCapLen, arr.length);
      for (const v of arr) {
        if (typeof v === "number" && Number.isFinite(v)) {
          minVal = Math.min(minVal, v);
          maxVal = Math.max(maxVal, v);
        }
      }
      seriesList.push({ run: r, values: arr, color: getRunColor(r.id) });
    }

    const totalLen = Math.max(state.frameCount, warmupOffset + maxCapLen);
    const xFor = (t) => padL + (totalLen <= 1 ? 0 : (t / (totalLen - 1)) * plotW);

    if (seriesList.length === 0 || !Number.isFinite(minVal)) {
      ctx.fillStyle = "#6f7f99";
      ctx.font = "11px ui-monospace, SFMono-Regular, Menlo, monospace";
      ctx.fillText(`No per-frame '${metric}' series recorded for this scenario`, padL, ch * 0.5);
      if (totalLen > 1 && state.frameIndex < totalLen) {
        const px = xFor(state.frameIndex);
        ctx.strokeStyle = "#e6edf7";
        ctx.lineWidth = 1.25;
        ctx.beginPath();
        ctx.moveTo(px, padT);
        ctx.lineTo(px, padT + plotH);
        ctx.stroke();
      }
      return;
    }

    if (Math.abs(maxVal - minVal) < 1e-6) {
      minVal = Math.max(0, minVal - 0.01);
      maxVal = maxVal + 0.01;
    } else {
      const pad = (maxVal - minVal) * 0.1;
      minVal = Math.max(0, minVal - pad * 0.5);
      maxVal += pad;
    }

    const yFor = (v) => padT + (1 - (v - minVal) / (maxVal - minVal)) * plotH;

    // Warmup region shading (when Include Warmup is enabled)
    if (warmupOffset > 0) {
      const warmEndX = xFor(warmupOffset - 0.5);
      ctx.fillStyle = "rgba(255, 209, 102, 0.09)";
      ctx.fillRect(padL, padT, Math.max(0, warmEndX - padL), plotH);
      ctx.strokeStyle = "rgba(255, 209, 102, 0.45)";
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.moveTo(warmEndX, padT);
      ctx.lineTo(warmEndX, padT + plotH);
      ctx.stroke();
      ctx.setLineDash([]);
      ctx.fillStyle = "#ffd166";
      ctx.font = "9px ui-monospace, SFMono-Regular, Menlo, monospace";
      ctx.fillText("Warmup", padL + 4, padT + 10);
    }

    // Motion vs Static Hold shaded halves (for non-static quality regimes)
    const scMeta = state.manifest.scenarios.find((s) => s.key === state.selectedScenarioKey);
    const isMovingScenario =
      scMeta &&
      scMeta.category !== "Static" &&
      scMeta.regime !== "static" &&
      metric !== "frame_gpu_ms" &&
      maxCapLen >= 4;
    if (isMovingScenario) {
      const capStartX = warmupOffset > 0 ? xFor(warmupOffset - 0.5) : padL;
      const midK = warmupOffset + Math.floor(maxCapLen / 2);
      const midX = xFor(midK - 0.5);
      ctx.fillStyle = "rgba(77, 163, 255, 0.05)";
      ctx.fillRect(capStartX, padT, Math.max(0, midX - capStartX), plotH);
      ctx.strokeStyle = "rgba(168, 182, 204, 0.25)";
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.moveTo(midX, padT);
      ctx.lineTo(midX, padT + plotH);
      ctx.stroke();
      ctx.setLineDash([]);
      ctx.fillStyle = "#6f7f99";
      ctx.font = "9px ui-monospace, SFMono-Regular, Menlo, monospace";
      ctx.fillText("Active Motion", capStartX + 4, padT + 10);
      ctx.fillText("Static Recovery", midX + 5, padT + 10);
    }

    // Y-axis gridlines & labels
    ctx.strokeStyle = "#1c2433";
    ctx.lineWidth = 1;
    ctx.fillStyle = "#6f7f99";
    ctx.font = "10px ui-monospace, SFMono-Regular, Menlo, monospace";
    for (let g = 0; g <= 2; g++) {
      const u = g / 2;
      const y = padT + u * plotH;
      const val = maxVal - u * (maxVal - minVal);
      ctx.beginPath();
      ctx.moveTo(padL, y);
      ctx.lineTo(padL + plotW, y);
      ctx.stroke();
      ctx.fillText(val.toFixed(3), 4, y + 3);
    }

    // Curves (offset by warmupOffset when warmup frames are shown)
    for (const s of seriesList) {
      ctx.strokeStyle = s.color;
      ctx.lineWidth = 1.75;
      ctx.beginPath();
      let started = false;
      for (let k = 0; k < s.values.length; k++) {
        const v = s.values[k];
        if (typeof v !== "number") continue;
        const x = xFor(warmupOffset + k);
        const y = yFor(v);
        if (!started) {
          ctx.moveTo(x, y);
          started = true;
        } else {
          ctx.lineTo(x, y);
        }
      }
      ctx.stroke();

      for (let k = 0; k < s.values.length; k++) {
        const v = s.values[k];
        if (typeof v !== "number") continue;
        ctx.fillStyle = s.color;
        ctx.beginPath();
        ctx.arc(xFor(warmupOffset + k), yFor(v), warmupOffset + k === state.frameIndex ? 3.5 : 2, 0, Math.PI * 2);
        ctx.fill();
      }
    }

    // Playhead vertical cursor
    if (state.frameIndex < totalLen) {
      const px = xFor(state.frameIndex);
      ctx.strokeStyle = "#e6edf7";
      ctx.lineWidth = 1.25;
      ctx.beginPath();
      ctx.moveTo(px, padT - 4);
      ctx.lineTo(px, padT + plotH + 2);
      ctx.stroke();
    }

    // X-axis frame ticks
    const tickStep = totalLen > 32 ? Math.ceil(totalLen / 16) : 1;
    for (let t = 0; t < totalLen; t += tickStep) {
      const ent = state.timelineEntries[t];
      const lbl = ent && ent.kind === "warmup" ? ent.label : String(ent ? ent.index : t);
      ctx.fillStyle = ent && ent.kind === "warmup" ? "#ffd166" : "#6f7f99";
      ctx.fillText(lbl, xFor(t) - (lbl.length > 2 ? 8 : 4), ch - 4);
    }
  }

  function formatFloatVal(v, digits) {
    if (v === null || v === undefined) return "--";
    if (Number.isNaN(v)) return "NaN";
    if (!Number.isFinite(v)) return v > 0 ? "+Inf" : "-Inf";
    return v.toFixed(digits === undefined ? 4 : digits);
  }

  // Right Inspector: 16x16 Loupe, Per-Engine RGB/Luma Table, Dev Float Readouts, and Pinned Waveform
  function renderInspector() {
    const loupeCanvas = document.getElementById("loupe-canvas");
    const lCtx = loupeCanvas.getContext("2d");
    lCtx.imageSmoothingEnabled = false;
    lCtx.fillStyle = "#05070a";
    lCtx.fillRect(0, 0, loupeCanvas.width, loupeCanvas.height);

    const coordsEl = document.getElementById("loupe-coords");
    const pinBadge = document.getElementById("loupe-pin-badge");
    const unpinBtn = document.getElementById("btn-unpin");
    const tableHost = document.getElementById("pixel-values-table");

    const target = state.pinnedPixel || state.hoverPixel;
    if (state.pinnedPixel) {
      pinBadge.textContent = `Pinned (${state.pinnedPixel.x}, ${state.pinnedPixel.y})`;
      pinBadge.classList.add("pinned");
      unpinBtn.classList.remove("hidden");
    } else {
      pinBadge.textContent = "Hover viewport (click to pin)";
      pinBadge.classList.remove("pinned");
      unpinBtn.classList.add("hidden");
    }

    if (!target) {
      coordsEl.textContent = "(x: --, y: --)";
      tableHost.replaceChildren(el("div", { className: "mono-subtle", textContent: "Move cursor over image to inspect texels." }));
      renderPixelWaveform(null);
      return;
    }

    coordsEl.textContent = `(${target.x}, ${target.y})`;

    const loupeSource = state.loupeSourceId || state.runs[0]?.id || REF_SOURCE_ID;
    const loupeLayer = state.layout === "pipeline" ? "capture" : state.layer;
    const loupeFrame = getProcessedSourceFrame(loupeSource, state.frameIndex, loupeLayer);
    const patch = 16;
    const half = Math.floor(patch / 2);
    const cellPx = loupeCanvas.width / patch;

    if (loupeFrame && loupeFrame.canvas) {
      const cw = loupeFrame.canvas.width || state.imageWidth;
      const ch = loupeFrame.canvas.height || state.imageHeight;
      const lx = Math.floor(((target.x + 0.5) / Math.max(1, state.imageWidth)) * cw);
      const ly = Math.floor(((target.y + 0.5) / Math.max(1, state.imageHeight)) * ch);
      lCtx.drawImage(
        loupeFrame.canvas,
        lx - half,
        ly - half,
        patch,
        patch,
        0,
        0,
        loupeCanvas.width,
        loupeCanvas.height
      );
      // Subtle texel grid
      lCtx.strokeStyle = "rgba(255, 255, 255, 0.08)";
      lCtx.lineWidth = 1;
      for (let i = 1; i < patch; i++) {
        const p = i * cellPx;
        lCtx.beginPath();
        lCtx.moveTo(p, 0);
        lCtx.lineTo(p, loupeCanvas.height);
        lCtx.moveTo(0, p);
        lCtx.lineTo(loupeCanvas.width, p);
        lCtx.stroke();
      }
      // Highlight center inspected texel
      lCtx.strokeStyle = "#ffd166";
      lCtx.lineWidth = 1.5;
      lCtx.strokeRect(half * cellPx, half * cellPx, cellPx, cellPx);
    }

    // Draw MV (cyan) & Camera+Depth (amber) arrows inside the 16x16 Loupe
    const devSrcId =
      loupeSource !== REF_SOURCE_ID && state.devManifests.has(loupeSource)
        ? loupeSource
        : getPrimaryDevSourceId();
    const devVec = devSrcId ? getPixelDevVectors(devSrcId, state.frameIndex, target.x, target.y) : null;
    if (devVec) {
      const cx = (half + 0.5) * cellPx;
      const cy = (half + 0.5) * cellPx;
      if (devVec.camDxOut !== null && Math.hypot(devVec.camDxOut, devVec.camDyOut) > 0.02) {
        drawArrow(
          lCtx,
          cx,
          cy,
          cx + devVec.camDxOut * cellPx,
          cy + devVec.camDyOut * cellPx,
          "#ffd166",
          1.75
        );
      }
      if (devVec.mvDxOut !== null && Math.hypot(devVec.mvDxOut, devVec.mvDyOut) > 0.02) {
        drawArrow(
          lCtx,
          cx,
          cy,
          cx + devVec.mvDxOut * cellPx,
          cy + devVec.mvDyOut * cellPx,
          "#2ec4b6",
          2.0
        );
      }
    }

    const hostChildren = [];

    // Per-engine RGB / Linear Y / Error readout at (target.x, target.y)
    const capIdx = getCaptureIndexForTimeline(state.frameIndex);
    const refCap = capIdx >= 0 ? getCaptureEntry(REF_SOURCE_ID, capIdx) : null;
    const pixIdx = (target.y * state.imageWidth + target.x) * 4;
    const rows = [];
    const sourcesToShow = [];
    if (refCap) sourcesToShow.push(REF_SOURCE_ID);
    for (const r of state.runs) sourcesToShow.push(r.id);

    if (capIdx >= 0) {
      for (const sid of sourcesToShow) {
        const cap = getCaptureEntry(sid, capIdx);
        if (!cap || pixIdx + 3 >= cap.rgba.length) continue;
        const R = cap.rgba[pixIdx];
        const G = cap.rgba[pixIdx + 1];
        const B = cap.rgba[pixIdx + 2];
        const Y = linearLumaAt(cap.rgba, pixIdx);
        const deltaStr =
          sid === REF_SOURCE_ID || !refCap
            ? "--"
            : pixelRmseLinear(cap.rgba, refCap.rgba, pixIdx).toFixed(4);
        const nameCell = el(
          "td",
          null,
          makeSwatchCanvas(`rgb(${R},${G},${B})`, 10),
          el("span", { textContent: getSourceLabel(sid) })
        );
        rows.push(
          el(
            "tr",
            null,
            nameCell,
            el("td", { textContent: `${R},${G},${B}` }),
            el("td", { textContent: Y.toFixed(3) }),
            el("td", { textContent: deltaStr })
          )
        );
      }
    }

    if (rows.length > 0) {
      hostChildren.push(
        el(
          "table",
          { className: "kv-table" },
          el(
            "thead",
            null,
            el(
              "tr",
              null,
              el("th", { textContent: "Source" }),
              el("th", { textContent: "sRGB" }),
              el("th", { textContent: "Lin Y" }),
              el("th", { textContent: "dRMSE" })
            )
          ),
          el("tbody", null, ...rows)
        )
      );
    }

    // Exact Dev Float Readouts at (sx, sy) & output (ox, oy)
    if (devSrcId) {
      const entry = getTimelineEntry(state.frameIndex);
      const curRec = getDevFrameRecord(devSrcId, entry.devKey);
      if (curRec) {
        const srcSub = getDevBufferSubrect(curRec, false);
        const dstSub = getDevBufferSubrect(curRec, true);
        const srcMapped = mapOutputPixelToSourceTexel(target.x, target.y, srcSub, state.devShowPadding);
        const dstMapped = mapOutputPixelToSourceTexel(target.x, target.y, dstSub, state.devShowPadding);
        const devRows = [];

        if (srcMapped) {
          const { sx, sy } = srcMapped;
          devRows.push(
            el(
              "tr",
              null,
              el("td", { textContent: "Src Texel" }),
              el("td", { textContent: `(${sx}, ${sy}) / ${srcSub.texW}x${srcSub.texH}` })
            )
          );

          const colorRes = getDevTensor(devSrcId, entry.devKey, "color");
          if (colorRes.tensor && sx < colorRes.tensor.width && sy < colorRes.tensor.height) {
            const ci = (sy * colorRes.tensor.width + sx) * colorRes.tensor.channels;
            const r = colorRes.tensor.data[ci];
            const g = colorRes.tensor.data[ci + 1];
            const b = colorRes.tensor.data[ci + 2];
            const bad = !Number.isFinite(r) || !Number.isFinite(g) || !Number.isFinite(b);
            devRows.push(
              el(
                "tr",
                null,
                el("td", { textContent: "Input HDR" }),
                el("td", {
                  className: bad ? "dev-val-nan" : "",
                  textContent: `${formatFloatVal(r, 3)}, ${formatFloatVal(g, 3)}, ${formatFloatVal(b, 3)}`,
                })
              )
            );
          } else if (colorRes.pending) {
            devRows.push(el("tr", null, el("td", { textContent: "Input HDR" }), el("td", { textContent: "loading..." })));
          }

          if (dstMapped) {
            const outRes = getDevTensor(devSrcId, entry.devKey, "output_hdr");
            if (outRes.tensor && dstMapped.sx < outRes.tensor.width && dstMapped.sy < outRes.tensor.height) {
              const oi = (dstMapped.sy * outRes.tensor.width + dstMapped.sx) * outRes.tensor.channels;
              const r = outRes.tensor.data[oi];
              const g = outRes.tensor.data[oi + 1];
              const b = outRes.tensor.data[oi + 2];
              const bad = !Number.isFinite(r) || !Number.isFinite(g) || !Number.isFinite(b);
              devRows.push(
                el(
                  "tr",
                  null,
                  el("td", { textContent: "Output HDR" }),
                  el("td", {
                    className: bad ? "dev-val-nan" : "",
                    textContent: `${formatFloatVal(r, 3)}, ${formatFloatVal(g, 3)}, ${formatFloatVal(b, 3)}`,
                  })
                )
              );
            }
          }

          const depthRes = getDevTensor(devSrcId, entry.devKey, "depth");
          if (depthRes.tensor && sx < depthRes.tensor.width && sy < depthRes.tensor.height) {
            const z = depthRes.tensor.data[sy * depthRes.tensor.width + sx];
            const vz = reconstructViewDistance(z, curRec.matrices?.projection);
            const vzStr = !Number.isFinite(vz) || z <= 1e-7 ? "sky/inf" : `${vz.toFixed(2)}`;
            devRows.push(
              el(
                "tr",
                null,
                el("td", { textContent: "Depth" }),
                el("td", {
                  className: !Number.isFinite(z) ? "dev-val-nan" : "",
                  textContent: `z=${formatFloatVal(z, 5)} | d=${vzStr}`,
                })
              )
            );
          }

          if (curRec.files?.mv?.npy) {
            const mvRes = getDevTensor(devSrcId, entry.devKey, "mv");
            if (mvRes.tensor && sx < mvRes.tensor.width && sy < mvRes.tensor.height) {
              const mi = (sy * mvRes.tensor.width + sx) * mvRes.tensor.channels;
              const u = mvRes.tensor.data[mi];
              const v = mvRes.tensor.data[mi + 1];
              const bad = !Number.isFinite(u) || !Number.isFinite(v);
              let txt;
              if (bad) {
                txt = `NaN/Inf (${u}, ${v})`;
              } else if (devVec?.mvInvalid) {
                txt = `INVALID (${u.toFixed(2)}, ${v.toFixed(2)})`;
              } else if (devVec && devVec.mvDxSrc !== null) {
                txt = `${devVec.mvDxSrc >= 0 ? "+" : ""}${devVec.mvDxSrc.toFixed(2)}, ${
                  devVec.mvDySrc >= 0 ? "+" : ""
                }${devVec.mvDySrc.toFixed(2)} px`;
              } else {
                txt = `${u.toFixed(4)}, ${v.toFixed(4)}`;
              }
              devRows.push(
                el(
                  "tr",
                  null,
                  el("td", { textContent: "MV -> prev" }),
                  el("td", { className: bad ? "dev-val-nan" : "dev-val-mv", textContent: txt })
                )
              );
            }
          }

          if (devVec && devVec.camDxSrc !== null) {
            const txt = `${devVec.camDxSrc >= 0 ? "+" : ""}${devVec.camDxSrc.toFixed(2)}, ${
              devVec.camDySrc >= 0 ? "+" : ""
            }${devVec.camDySrc.toFixed(2)} px`;
            devRows.push(
              el(
                "tr",
                null,
                el("td", { textContent: "Cam -> prev" }),
                el("td", { className: "dev-val-cam", textContent: txt })
              )
            );
          }
        }

        if (devRows.length > 0) {
          hostChildren.push(
            el(
              "div",
              { className: "dev-loupe-section" },
              el("div", {
                className: "dev-loupe-title",
                textContent: `Dev Float Readout (${entry.devKey})`,
              }),
              el("table", { className: "kv-table" }, el("tbody", null, ...devRows))
            )
          );
        }
      }
    }

    if (hostChildren.length === 0) {
      hostChildren.push(el("div", { className: "mono-subtle", textContent: "No pixel buffers loaded for this frame." }));
    }
    tableHost.replaceChildren(...hostChildren);

    renderPixelWaveform(target);
  }

  function renderPixelWaveform(target) {
    const canvas = document.getElementById("waveform-canvas");
    const ctx = canvas.getContext("2d");
    const cw = canvas.width;
    const ch = canvas.height;
    ctx.fillStyle = "#0b0e14";
    ctx.fillRect(0, 0, cw, ch);

    const nFrames = state.captureFrameCount;
    if (!target || nFrames < 2) {
      ctx.fillStyle = "#6f7f99";
      ctx.font = "10px ui-monospace, SFMono-Regular, Menlo, monospace";
      ctx.fillText(
        nFrames < 2 ? "Single-frame scenario" : "Hover or click a pixel to plot Y(t)",
        12,
        ch * 0.5
      );
      return;
    }

    const padL = 34;
    const padR = 8;
    const padT = 8;
    const padB = 14;
    const plotW = cw - padL - padR;
    const plotH = ch - padT - padB;
    const pixOff = (target.y * state.imageWidth + target.x) * 4;

    const traces = [];
    let minY = Infinity;
    let maxY = -Infinity;

    if (state.referenceBuffers.size > 0) {
      const vals = [];
      for (let k = 0; k < nFrames; k++) {
        const ent = getCaptureEntry(REF_SOURCE_ID, k);
        const y = ent && pixOff + 3 < ent.rgba.length ? linearLumaAt(ent.rgba, pixOff) : null;
        if (y !== null) {
          minY = Math.min(minY, y);
          maxY = Math.max(maxY, y);
        }
        vals.push(y);
      }
      traces.push({ color: REF_COLOR, dashed: true, vals });
    }

    for (const r of state.runs) {
      if (!state.enabledRunIds.has(r.id) && state.runs.length > 1) continue;
      const vals = [];
      let any = false;
      for (let k = 0; k < nFrames; k++) {
        const ent = getCaptureEntry(r.id, k);
        const y = ent && pixOff + 3 < ent.rgba.length ? linearLumaAt(ent.rgba, pixOff) : null;
        if (y !== null) {
          any = true;
          minY = Math.min(minY, y);
          maxY = Math.max(maxY, y);
        }
        vals.push(y);
      }
      if (any) traces.push({ color: getRunColor(r.id), dashed: false, vals });
    }

    if (!Number.isFinite(minY)) return;
    if (Math.abs(maxY - minY) < 0.01) {
      minY = Math.max(0, minY - 0.01);
      maxY = Math.min(1, maxY + 0.01);
    } else {
      const pad = (maxY - minY) * 0.12;
      minY = Math.max(0, minY - pad);
      maxY = Math.min(1.05, maxY + pad);
    }

    const xFor = (k) => padL + (k / Math.max(1, nFrames - 1)) * plotW;
    const yFor = (v) => padT + (1 - (v - minY) / Math.max(1e-5, maxY - minY)) * plotH;

    ctx.fillStyle = "#6f7f99";
    ctx.font = "9px ui-monospace, SFMono-Regular, Menlo, monospace";
    ctx.fillText(maxY.toFixed(2), 2, padT + 6);
    ctx.fillText(minY.toFixed(2), 2, padT + plotH);

    for (const tr of traces) {
      ctx.strokeStyle = tr.color;
      ctx.lineWidth = tr.dashed ? 1.25 : 1.6;
      ctx.setLineDash(tr.dashed ? [3, 3] : []);
      ctx.beginPath();
      let started = false;
      for (let k = 0; k < tr.vals.length; k++) {
        const v = tr.vals[k];
        if (v === null) continue;
        const x = xFor(k);
        const y = yFor(v);
        if (!started) {
          ctx.moveTo(x, y);
          started = true;
        } else {
          ctx.lineTo(x, y);
        }
      }
      ctx.stroke();
    }
    ctx.setLineDash([]);

    const capIdx = getCaptureIndexForTimeline(state.frameIndex);
    if (capIdx >= 0 && capIdx < nFrames) {
      const px = xFor(capIdx);
      ctx.strokeStyle = "#ffd166";
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(px, padT);
      ctx.lineTo(px, padT + plotH);
      ctx.stroke();
    }
  }

  function formatMetaValue(val) {
    if (val === null || val === undefined) return "--";
    if (typeof val === "boolean") return val ? "true" : "false";
    if (typeof val === "number") {
      if (!Number.isFinite(val)) return String(val);
      if (Number.isInteger(val)) return String(val);
      return Math.abs(val) < 1e-3 && val !== 0 ? val.toExponential(3) : Number(val.toFixed(5)).toString();
    }
    if (Array.isArray(val)) {
      return `[${val.map((v) => formatMetaValue(v)).join(", ")}]`;
    }
    return String(val);
  }

  function formatMat4Text(arr) {
    if (!Array.isArray(arr) || arr.length < 16) return "--";
    const lines = [];
    // Column-major 4x4 -> print rows 0..3
    for (let r = 0; r < 4; r++) {
      const cells = [];
      for (let c = 0; c < 4; c++) {
        const v = arr[c * 4 + r];
        const s = typeof v === "number" && Number.isFinite(v) ? v.toFixed(4) : String(v);
        cells.push(s.padStart(10, " "));
      }
      lines.push(cells.join(" "));
    }
    return lines.join("\n");
  }

  function syncInspectorTabs() {
    const hasDev = hasAnyActiveDevManifest();
    const isMeta = state.inspectorTab === "metadata" && hasDev;
    for (const btn of document.querySelectorAll("#inspector-tabs .seg-btn")) {
      btn.classList.toggle("active", btn.dataset.tab === (isMeta ? "metadata" : "metrics"));
    }
    document.getElementById("scenario-metrics-table").classList.toggle("hidden", isMeta);
    document.getElementById("dev-metadata-panel").classList.toggle("hidden", !isMeta);
    const badge = document.getElementById("inspector-tab-badge");
    if (isMeta) {
      const ent = getTimelineEntry(state.frameIndex);
      badge.textContent = ent.devKey;
    } else {
      badge.textContent = "";
    }
  }

  function renderDevMetadataPanel() {
    const host = document.getElementById("dev-metadata-panel");
    const sid = getPrimaryDevSourceId();
    if (!sid) {
      host.replaceChildren(
        el("div", { className: "mono-subtle", textContent: "No dev metadata loaded (run taa_harness with --dev)." })
      );
      return;
    }
    const dm = state.devManifests.get(sid);
    const entry = getTimelineEntry(state.frameIndex);
    const cur = getDevFrameRecord(sid, entry.devKey);
    const prev = getPreviousDevFrameRecord(sid, entry.devKey);

    const blocks = [];

    // Repro Command card with one-click Copy
    if (dm.repro_command) {
      const copyBtn = el("button", {
        type: "button",
        className: "btn btn-xs",
        textContent: "Copy Repro",
        onClick: () => {
          if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
            navigator.clipboard
              .writeText(dm.repro_command)
              .then(() => {
                copyBtn.textContent = "Copied!";
                setTimeout(() => {
                  copyBtn.textContent = "Copy Repro";
                }, 1400);
              })
              .catch(() => {
                copyBtn.textContent = "Select text";
              });
          } else {
            copyBtn.textContent = "Select text";
          }
        },
      });
      blocks.push(
        el(
          "div",
          { className: "dev-repro-box" },
          el(
            "div",
            { className: "dev-repro-header" },
            el("span", { className: "dev-meta-heading", textContent: "Single-Scenario Repro CLI" }),
            copyBtn
          ),
          el("div", { className: "dev-repro-cmd", textContent: dm.repro_command })
        )
      );
    }

    if (!cur) {
      blocks.push(
        el("div", { className: "mono-subtle", textContent: `No dispatch metadata captured for ${entry.devKey}.` })
      );
      host.replaceChildren(...blocks);
      return;
    }

    const makeKvGroup = (heading, pairs) => {
      const rows = [];
      for (const [label, curVal, prevVal, isWarn] of pairs) {
        const curStr = formatMetaValue(curVal);
        const prevStr = prev ? formatMetaValue(prevVal) : curStr;
        const changed = prev !== null && curStr !== prevStr;
        const cls = isWarn ? "dev-meta-row-warn" : changed ? "dev-meta-row-changed" : "";
        rows.push(
          el(
            "tr",
            { className: cls, title: changed ? `Previous (${prev.key}): ${prevStr}` : "" },
            el("td", { textContent: label }),
            el("td", { textContent: curStr })
          )
        );
      }
      return el(
        "div",
        { className: "dev-meta-group" },
        el("div", { className: "dev-meta-heading", textContent: heading }),
        el("table", { className: "kv-table" }, el("tbody", null, ...rows))
      );
    };

    const d = cur.dispatch || {};
    const pd = prev?.dispatch || {};
    blocks.push(
      makeKvGroup(`Dispatch (${cur.key}${prev ? ` vs ${prev.key}` : ""})`, [
        ["backend", dm.backend, dm.backend],
        ["sequence_index", d.sequence_index, pd.sequence_index],
        ["source_tex", d.source_texture_size, pd.source_texture_size],
        ["output_tex", d.output_texture_size, pd.output_texture_size],
        ["source_vp", d.source_viewport, pd.source_viewport],
        ["target_vp", d.target_viewport, pd.target_viewport],
        ["vk_src_offset", d.vk_source_view_offset, pd.vk_source_view_offset],
        ["vk_dst_offset", d.vk_target_view_offset, pd.vk_target_view_offset],
        ["jitter", d.jitter, pd.jitter],
        ["prev_jitter", d.previous_jitter, pd.previous_jitter],
        ["mv_scale", d.motion_vector_scale, pd.motion_vector_scale],
        ["mv_offset", d.motion_vector_offset, pd.motion_vector_offset],
        ["upscaling", d.upscaling, pd.upscaling],
        ["sharpness", d.sharpness, pd.sharpness],
        ["feedback", d.feedback, pd.feedback],
        ["variance_gamma", d.variance_gamma, pd.variance_gamma],
        ["motion_hold", d.motion_hold_amount, pd.motion_hold_amount],
        ["ev100", d.ev100, pd.ev100],
        ["raw_exposure", d.raw_exposure, pd.raw_exposure],
        ["min_depth", d.min_depth, pd.min_depth],
        ["max_depth", d.max_depth, pd.max_depth],
        ["color_fmt", d.color_format, pd.color_format],
        ["depth_fmt", d.depth_format, pd.depth_format],
        ["mv_fmt", d.motion_vectors_format, pd.motion_vectors_format],
        ["output_fmt", d.output_format, pd.output_format],
        ["has_mv", d.has_motion_vectors, pd.has_motion_vectors],
        ["has_depth_hist", d.has_depth_history, pd.has_depth_history],
      ])
    );

    const cam = cur.camera || {};
    const pcam = prev?.camera || {};
    blocks.push(
      makeKvGroup("Camera & Motion", [
        ["eye", cam.eye, pcam.eye],
        ["target", cam.target, pcam.target],
        ["motion_time", cur.motion_time, prev?.motion_time],
        ["motion_idx", cur.motion_frame_index, prev?.motion_frame_index],
      ])
    );

    // Per-buffer stats table (highlighting NaN / Inf counts)
    if (cur.stats && typeof cur.stats === "object") {
      const statRows = [];
      for (const [bName, st] of Object.entries(cur.stats)) {
        if (!st) continue;
        const badCount = Number(st.nan_count || 0) + Number(st.inf_count || 0);
        statRows.push(
          el(
            "tr",
            { className: badCount > 0 ? "dev-meta-row-warn" : "" },
            el("td", { textContent: bName }),
            el("td", {
              textContent: `[${formatMetaValue(st.min)}..${formatMetaValue(st.max)}] nan:${st.nan_count || 0} inf:${
                st.inf_count || 0
              }`,
            })
          )
        );
      }
      if (statRows.length > 0) {
        blocks.push(
          el(
            "div",
            { className: "dev-meta-group" },
            el("div", { className: "dev-meta-heading", textContent: "Buffer Stats" }),
            el("table", { className: "kv-table" }, el("tbody", null, ...statRows))
          )
        );
      }
    }

    // Collapsible 4x4 Matrices
    if (cur.matrices) {
      const matText = [
        "vulkan_projection:\n" + formatMat4Text(cur.matrices.vulkan_projection),
        "view:\n" + formatMat4Text(cur.matrices.view),
        "projection:\n" + formatMat4Text(cur.matrices.projection),
        "reprojection:\n" + formatMat4Text(cur.matrices.reprojection),
      ].join("\n\n");
      blocks.push(
        el(
          "details",
          { className: "dev-matrix-details" },
          el("summary", { textContent: "4x4 Matrices (vulkan_projection, view, projection, reprojection)" }),
          el("pre", { className: "dev-matrix-pre", textContent: matText })
        )
      );
    }

    host.replaceChildren(...blocks);
  }

  function renderScenarioMetricsTable() {
    syncInspectorTabs();
    const host = document.getElementById("scenario-metrics-table");
    const metricRows = [
      ["edge_rmse_mean", "Edge RMSE", false],
      ["rmse_mean", "Whole RMSE", false],
      ["edge_ghost_peak", "Ghost Peak", false],
      ["edge_end_rmse", "End RMSE", false],
      ["edge_tail_error", "Tail Error", false],
      ["edge_recovery_frames", "Recovery Frms", false],
      ["detail_transfer_mean", "Detail Xfer", true],
      ["spurious_hf_mean", "Spurious HF", false],
      ["residual_flicker_top1pct_rms", "Flicker Top1%", false],
      ["subpixel_ring_flicker_rms", "Star Ring RMS", false],
      ["upscaler_gpu_ms_p50", "Upscaler P50 ms", false],
      ["frame_gpu_ms_p50", "Frame P50 ms", false],
    ];

    const headerCells = [el("th", { textContent: "Metric" })];
    for (const r of state.runs) {
      headerCells.push(el("th", { textContent: r.label.slice(0, 12), title: r.label }));
    }

    const bodyRows = [];
    for (const [mKey, mLabel, higherBetter] of metricRows) {
      const vals = state.runs.map((r) => {
        const sc = getScenarioEntry(r, state.selectedScenarioKey);
        return sc && sc.scalars && typeof sc.scalars[mKey] === "number" ? sc.scalars[mKey] : null;
      });
      if (vals.every((v) => v === null)) continue;

      const baseVal = vals[0];
      const cells = [el("td", { textContent: mLabel, title: mKey })];
      vals.forEach((v, idx) => {
        if (v === null) {
          cells.push(el("td", { textContent: "--" }));
          return;
        }
        let cls = "";
        if (idx > 0 && baseVal !== null && mKey !== "edge_recovery_frames") {
          const diff = v - baseVal;
          if (Math.abs(diff) > 1e-4) {
            const improved = higherBetter ? diff > 0 : diff < 0;
            cls = improved ? "delta-good" : "delta-bad";
          }
        }
        const formatted = mKey === "edge_recovery_frames" ? String(Math.round(v)) : v.toFixed(4);
        cells.push(el("td", { className: cls, textContent: formatted }));
      });
      bodyRows.push(el("tr", null, ...cells));
    }

    if (bodyRows.length === 0) {
      host.replaceChildren(el("div", { className: "mono-subtle", textContent: "No scalar metrics in this scenario." }));
    } else {
      host.replaceChildren(
        el(
          "table",
          { className: "kv-table" },
          el("thead", null, el("tr", null, ...headerCells)),
          el("tbody", null, ...bodyRows)
        )
      );
    }

    if (state.inspectorTab === "metadata") {
      renderDevMetadataPanel();
    }
  }

  // Top Run Pills, Warnings & 4-Axis Qualification Scorecard
  function renderRunPillsAndScorecard() {
    const pillsHost = document.getElementById("run-pills");
    const pills = [];

    const refPill = el(
      "button",
      {
        type: "button",
        className: `run-pill ${state.showReferenceInGrid ? "active" : ""}`,
        title: "Toggle Ground Truth Reference tile in Grid mode",
        onClick: () => {
          state.showReferenceInGrid = !state.showReferenceInGrid;
          renderRunPillsAndScorecard();
          rebuildTiles();
          renderAllViewports();
        },
      },
      makeSwatchCanvas(REF_COLOR, 9),
      el("span", { textContent: "Reference" })
    );
    pills.push(refPill);

    state.runs.forEach((r, idx) => {
      const active = state.enabledRunIds.has(r.id);
      const pill = el(
        "button",
        {
          type: "button",
          className: `run-pill ${active ? "active" : ""}`,
          title: `Toggle [${idx + 1}] ${r.label}`,
          onClick: () => {
            if (state.enabledRunIds.has(r.id) && state.enabledRunIds.size > 1) {
              state.enabledRunIds.delete(r.id);
            } else {
              state.enabledRunIds.add(r.id);
            }
            renderRunPillsAndScorecard();
            rebuildTiles();
            renderAll();
          },
        },
        makeSwatchCanvas(getRunColor(r.id), 9),
        el("span", { textContent: `[${idx + 1}] ${r.label}` })
      );
      pills.push(pill);
    });
    pillsHost.replaceChildren(...pills);

    // Warning banner (schedule mismatches)
    const banner = document.getElementById("warning-banner");
    const warnings = [...(state.manifest.schedule_warnings || [])];
    if (warnings.length > 0) {
      banner.textContent = warnings.join("   |   ");
      banner.classList.remove("hidden");
    } else {
      banner.classList.add("hidden");
    }

    // 4-Axis Scorecard Drawer
    const drawer = document.getElementById("scorecard-drawer");
    const hasAnySummary = state.runs.some(
      (r) => Array.isArray(r.benchmark_summaries) && r.benchmark_summaries.length > 0
    );
    if (!hasAnySummary) {
      drawer.replaceChildren(
        el("div", {
          className: "mono-subtle",
          textContent: "Single-model run loaded (pass -b / --perf to populate 4-axis qualification scorecard).",
        })
      );
      return;
    }

    const cols = [
      ["spatial_quality_db", "Spatial (dB)", true, 2],
      ["spatial_rmse", "Spatial RMSE", false, 4],
      ["spatial_detail_transfer_pct", "Detail %", true, 1],
      ["spatial_spurious_hf_pct", "Ringing %", false, 1],
      ["temporal_stability_db", "Temporal (dB)", true, 2],
      ["temporal_flicker_rms", "Flicker 1%", false, 4],
      ["motion_robustness_db", "Motion (dB)", true, 2],
      ["motion_tracked_db", "Tracked (dB)", true, 2],
      ["motion_unmodeled_db", "Unmod. (dB)", true, 2],
      ["perf_upscaler_gpu_ms", "Upscaler ms", false, 3],
      ["perf_frame_gpu_ms", "Frame ms", false, 3],
    ];

    const ths = [el("th", { textContent: "Run (Upscale)" })];
    for (const [, label] of cols) ths.push(el("th", { textContent: label }));
    ths.push(el("th", { textContent: "CTS" }));

    const baseSum = state.runs[0]?.benchmark_summaries?.[0] || null;
    const trs = [];
    for (const r of state.runs) {
      for (const s of r.benchmark_summaries || []) {
        const tds = [
          el(
            "td",
            null,
            makeSwatchCanvas(getRunColor(r.id), 9),
            el("span", { textContent: ` ${r.label} (${s.upscaling}x)` })
          ),
        ];
        for (const [key, , higherBetter, digits] of cols) {
          const val = s[key];
          if (typeof val !== "number" || val === 0) {
            tds.push(el("td", { textContent: "--" }));
            continue;
          }
          let cls = "";
          if (baseSum && s !== baseSum && typeof baseSum[key] === "number" && baseSum[key] !== 0) {
            const d = val - baseSum[key];
            if (Math.abs(d) > 1e-4) {
              cls = (higherBetter ? d > 0 : d < 0) ? "delta-good" : "delta-bad";
            }
          }
          tds.push(el("td", { className: cls, textContent: val.toFixed(digits) }));
        }
        tds.push(
          el("td", {
            className: s.cts_valid ? "delta-good" : "delta-neutral",
            textContent: s.cts_valid ? "PASS" : "--",
          })
        );
        trs.push(el("tr", null, ...tds));
      }
    }

    drawer.replaceChildren(
      el(
        "table",
        { className: "scorecard-table" },
        el("thead", null, el("tr", null, ...ths)),
        el("tbody", null, ...trs)
      )
    );
  }

  // Left Scenario List Sidebar
  function renderScenarioSidebar() {
    const listEl = document.getElementById("scenario-list");
    const baseRun = state.runs[0] || null;
    const candRun = state.runs[1] || state.runs[0] || null;

    let items = state.manifest.scenarios.filter((sc) => {
      if (state.categoryFilter === "all") return true;
      if (state.categoryFilter === "Static") return sc.category === "Static" || sc.regime === "static";
      if (state.categoryFilter === "Motion") {
        return (
          sc.category === "Drift" ||
          sc.category === "Tracked Motion" ||
          sc.category === "Unmodeled Motion" ||
          sc.regime === "camera" ||
          sc.regime === "object"
        );
      }
      if (state.categoryFilter === "Perf") return sc.category === "Perf";
      return true;
    });

    function metricForSort(scKey) {
      const bSc = getScenarioEntry(baseRun, scKey);
      const cSc = getScenarioEntry(candRun, scKey);
      if (state.scenarioSort === "delta_edge") {
        const bv = bSc?.scalars?.edge_rmse_mean ?? 0;
        const cv = cSc?.scalars?.edge_rmse_mean ?? bv;
        return cv - bv;
      }
      if (state.scenarioSort === "ghost_peak") {
        return cSc?.scalars?.edge_ghost_peak ?? 0;
      }
      if (state.scenarioSort === "flicker") {
        return cSc?.scalars?.residual_flicker_top1pct_rms ?? 0;
      }
      return 0;
    }

    if (state.scenarioSort !== "default") {
      items = [...items].sort((a, b) => metricForSort(b.key) - metricForSort(a.key));
    }

    const cards = items.map((sc) => {
      const bSc = getScenarioEntry(baseRun, sc.key);
      const cSc = getScenarioEntry(candRun, sc.key);
      let badgeText = "";
      let badgeCls = "delta-neutral";

      if (state.runs.length >= 2 && bSc?.scalars?.edge_rmse_mean !== undefined && cSc?.scalars?.edge_rmse_mean !== undefined) {
        const d = cSc.scalars.edge_rmse_mean - bSc.scalars.edge_rmse_mean;
        badgeText = `${d >= 0 ? "+" : ""}${d.toFixed(4)}`;
        if (Math.abs(d) > 0.0005) badgeCls = d < 0 ? "delta-good" : "delta-bad";
      } else if (bSc?.scalars?.edge_rmse_mean !== undefined) {
        badgeText = `eRMSE ${bSc.scalars.edge_rmse_mean.toFixed(3)}`;
      } else if (bSc?.scalars?.upscaler_gpu_ms_p50 !== undefined) {
        badgeText = `${bSc.scalars.upscaler_gpu_ms_p50.toFixed(2)} ms`;
      }

      const scHasDev = state.runs.some((r) => Boolean(getScenarioEntry(r, sc.key)?.assets?.dev));
      return el(
        "button",
        {
          type: "button",
          className: `scenario-card ${sc.key === state.selectedScenarioKey ? "active" : ""}`,
          onClick: () => selectScenario(sc.key),
        },
        el(
          "div",
          { className: "sc-row-top" },
          el("span", { className: "sc-name", textContent: sc.regime, title: sc.key }),
          el(
            "span",
            { className: "sc-tags-row" },
            scHasDev ? el("span", { className: "dev-tag", textContent: "DEV" }) : null,
            el("span", { className: "sc-upscale", textContent: `${sc.upscaling}x` })
          )
        ),
        el(
          "div",
          { className: "sc-row-bottom" },
          el("span", { textContent: sc.category }),
          el("span", { className: badgeCls, textContent: badgeText })
        )
      );
    });

    listEl.replaceChildren(...cards);
  }

  function syncPipelineSourceSelect() {
    const pipeSel = document.getElementById("select-pipeline-source");
    const devRuns = state.runs.filter((r) => state.devManifests.has(r.id));
    const pipeList = devRuns.length > 0 ? devRuns : state.runs;
    pipeSel.replaceChildren(
      ...pipeList.map((r) => el("option", { value: r.id, textContent: r.label }))
    );
    const validIds = new Set(pipeList.map((r) => r.id));
    if (!validIds.has(state.pipelineSourceId)) {
      state.pipelineSourceId = pipeList[0]?.id || null;
    }
    if (state.pipelineSourceId) {
      pipeSel.value = state.pipelineSourceId;
    }
  }

  function populateSourceSelects() {
    const opts = getAllSourceOptions();
    const ids = ["select-split-a", "select-split-b", "select-flip-source", "select-compare-ref", "select-loupe-source"];
    for (const domId of ids) {
      const sel = document.getElementById(domId);
      sel.replaceChildren(
        ...opts.map((o) => el("option", { value: o.id, textContent: o.label }))
      );
    }
    state.splitSourceA = state.runs[0]?.id || REF_SOURCE_ID;
    state.splitSourceB = state.runs[1]?.id || REF_SOURCE_ID;
    state.flipSource = state.runs[0]?.id || REF_SOURCE_ID;
    state.flipAltSource = state.runs[1]?.id || REF_SOURCE_ID;
    state.compareRefId = REF_SOURCE_ID;
    state.loupeSourceId = state.runs[0]?.id || REF_SOURCE_ID;

    document.getElementById("select-split-a").value = state.splitSourceA;
    document.getElementById("select-split-b").value = state.splitSourceB;
    document.getElementById("select-flip-source").value = state.flipSource;
    document.getElementById("select-compare-ref").value = state.compareRefId;
    document.getElementById("select-loupe-source").value = state.loupeSourceId;
    syncPipelineSourceSelect();
  }

  function syncToolbarVisibility() {
    const hasDev = hasAnyActiveDevManifest();
    const isPipeline = state.layout === "pipeline" && hasDev;

    document.getElementById("split-controls").classList.toggle("hidden", state.layout !== "split");
    document.getElementById("flip-controls").classList.toggle("hidden", state.layout !== "flip");
    document.getElementById("pipeline-controls").classList.toggle("hidden", !isPipeline);

    const needsHeatmapBar =
      (!isPipeline && (state.layer === "heatmap" || state.layer === "signed" || state.layer === "flicker")) ||
      (isPipeline && (state.pipelineSlot6 === "heatmap" || state.pipelineSlot6 === "signed"));
    document.getElementById("heatmap-controls").classList.toggle("hidden", !needsHeatmapBar);
    const effErrLayer = isPipeline ? state.pipelineSlot6 : state.layer;
    document.getElementById("select-error-mode").classList.toggle("hidden", effErrLayer !== "heatmap");
    document.getElementById("select-flicker-mode").classList.toggle("hidden", effErrLayer !== "flicker");

    const showDevBar = hasDev && (isPipeline || isDevLayer(state.layer));
    document.getElementById("dev-controls").classList.toggle("hidden", !showDevBar);
    if (showDevBar) {
      const showHdr =
        isPipeline ||
        state.layer === "dev_color" ||
        state.layer === "dev_output_hdr" ||
        state.layer === "dev_warp_mv" ||
        state.layer === "dev_warp_cam";
      const showDepth = isPipeline || state.layer === "dev_depth";
      const showMv = isPipeline || state.layer === "dev_mv";
      const showWarp =
        state.layer === "dev_warp_err" || (isPipeline && state.pipelineSlot6 === "dev_warp_err");

      document.getElementById("dev-hdr-controls").classList.toggle("hidden", !showHdr);
      document.getElementById("dev-depth-controls").classList.toggle("hidden", !showDepth);
      document.getElementById("dev-mv-controls").classList.toggle("hidden", !showMv);
      document.getElementById("dev-warp-controls").classList.toggle("hidden", !showWarp);

      const evSign = state.devEv >= 0 ? "+" : "";
      document.getElementById("readout-dev-ev").textContent = `${evSign}${state.devEv.toFixed(2)}`;
      document.getElementById("readout-dev-mv-scale").textContent = `${state.devMvScalePx}px`;
      document.getElementById("readout-dev-warp-gain").textContent = `${state.devWarpGain}x`;
      document.getElementById("btn-dev-nan").classList.toggle("active", state.devShowNan);
      document.getElementById("btn-dev-quiver").classList.toggle("active", state.devShowQuiver);
      document.getElementById("btn-dev-padding").classList.toggle("active", state.devShowPadding);
    }

    for (const btn of document.querySelectorAll("#layout-buttons .seg-btn")) {
      btn.classList.toggle("active", btn.dataset.layout === state.layout);
    }

    const tauEl = document.getElementById("readout-threshold");
    if (effErrLayer === "heatmap" && state.errorMode === "srgb_lsb") {
      tauEl.textContent = `${Math.round(state.threshold * 255)} LSB`;
    } else {
      tauEl.textContent = state.threshold.toFixed(3);
    }
    document.getElementById("readout-gain").textContent = `${state.gain}x`;
  }

  function syncZoomButtons() {
    for (const btn of document.querySelectorAll("#zoom-buttons .seg-btn")) {
      btn.classList.toggle("active", Number(btn.dataset.zoom) === state.zoomMode);
    }
  }

  function syncFrameControls() {
    const slider = document.getElementById("slider-frame");
    slider.max = String(Math.max(0, state.frameCount - 1));
    slider.value = String(state.frameIndex);

    const ent = getTimelineEntry(state.frameIndex);
    const pad2 = (n) => String(n).padStart(2, "0");
    let statusStr;
    if (ent.kind === "warmup") {
      statusStr = `Warmup ${pad2(ent.index)} (${ent.label}) [Warmup]`;
    } else {
      const scMeta = state.manifest?.scenarios?.find((s) => s.key === state.selectedScenarioKey);
      let phase = "";
      if (scMeta && scMeta.category !== "Static" && scMeta.regime !== "static" && state.captureFrameCount >= 4) {
        const mid = Math.floor(state.captureFrameCount / 2);
        phase = ent.index < mid ? " [Motion]" : " [Recovery]";
      }
      statusStr = `Frame ${pad2(ent.index)} / ${pad2(Math.max(0, state.captureFrameCount - 1))}${phase}`;
    }
    document.getElementById("frame-status").textContent = statusStr;
    document.getElementById("btn-play").textContent = state.playing ? "Pause" : "Play";
  }

  function setFrame(index) {
    const clamped = Math.max(0, Math.min(state.frameCount - 1, index));
    if (clamped === state.frameIndex) return;
    state.frameIndex = clamped;
    prefetchDevTensorsForCurrentFrame();
    syncFrameControls();
    renderAllViewports();
    renderTimelineChart();
    renderInspector();
    if (state.inspectorTab === "metadata") {
      syncInspectorTabs();
      renderDevMetadataPanel();
    }
  }

  function stepFrame(delta) {
    if (state.frameCount <= 1) return;
    const next = (state.frameIndex + delta + state.frameCount) % state.frameCount;
    setFrame(next);
  }

  function selectScenario(scenarioKey) {
    state.selectedScenarioKey = scenarioKey;
    renderScenarioSidebar();
    renderScenarioMetricsTable();
    loadScenarioAssets(scenarioKey);
  }

  function renderAllViewports() {
    for (const t of state.tileViews) {
      renderTile(t);
    }
  }

  function renderAll() {
    syncDevControlsAvailability();
    syncToolbarVisibility();
    syncFrameControls();
    renderAllViewports();
    renderTimelineChart();
    renderInspector();
    renderScenarioMetricsTable();
  }

  // Playback RAF loop
  function tickPlayback(nowMs) {
    if (state.playing && state.frameCount > 1) {
      const interval = 1000 / Math.max(1, state.fps);
      if (nowMs - state.lastTickMs >= interval) {
        state.lastTickMs = nowMs;
        if (state.loopMode === "pingpong") {
          let next = state.frameIndex + state.playDirection;
          if (next >= state.frameCount) {
            state.playDirection = -1;
            next = Math.max(0, state.frameCount - 2);
          } else if (next < 0) {
            state.playDirection = 1;
            next = Math.min(state.frameCount - 1, 1);
          }
          setFrame(next);
        } else {
          setFrame((state.frameIndex + 1) % state.frameCount);
        }
      }
    }
    requestAnimationFrame(tickPlayback);
  }

  function toggleWarmupTimeline() {
    if (!hasAnyActiveDevManifest() || getWarmupCountForPrimaryDev() === 0) return;
    state.includeWarmup = !state.includeWarmup;
    rebuildTimelineEntries(true);
    prefetchDevTensorsForCurrentFrame();
    renderAll();
  }

  function togglePaddingView() {
    if (!hasAnyActiveDevManifest()) return;
    state.devShowPadding = !state.devShowPadding;
    clearDerivedCaches();
    renderAll();
  }

  function bindUiControls() {
    document.getElementById("btn-scorecard").addEventListener("click", () => {
      const drawer = document.getElementById("scorecard-drawer");
      drawer.classList.toggle("hidden");
      document.getElementById("btn-scorecard").classList.toggle("active", !drawer.classList.contains("hidden"));
      setTimeout(() => renderAll(), 0);
    });

    const modal = document.getElementById("shortcuts-modal");
    document.getElementById("btn-shortcuts").addEventListener("click", () => modal.classList.remove("hidden"));
    document.getElementById("btn-close-shortcuts").addEventListener("click", () => modal.classList.add("hidden"));
    modal.addEventListener("click", (ev) => {
      if (ev.target === modal) modal.classList.add("hidden");
    });

    for (const btn of document.querySelectorAll("#layout-buttons .seg-btn")) {
      btn.addEventListener("click", () => {
        if (btn.dataset.layout === "pipeline" && !hasAnyActiveDevManifest()) return;
        state.layout = btn.dataset.layout;
        prefetchDevTensorsForCurrentFrame();
        syncToolbarVisibility();
        rebuildTiles();
        renderAllViewports();
        renderInspector();
      });
    }

    document.getElementById("select-split-a").addEventListener("change", (ev) => {
      state.splitSourceA = ev.target.value;
      rebuildTiles();
      renderAllViewports();
    });
    document.getElementById("select-split-b").addEventListener("change", (ev) => {
      state.splitSourceB = ev.target.value;
      rebuildTiles();
      renderAllViewports();
    });
    document.getElementById("btn-split-axis").addEventListener("click", (ev) => {
      state.splitVertical = !state.splitVertical;
      ev.target.textContent = state.splitVertical ? "Vert" : "Horiz";
      renderAllViewports();
    });

    document.getElementById("select-flip-source").addEventListener("change", (ev) => {
      state.flipAltSource = state.flipSource;
      state.flipSource = ev.target.value;
      rebuildTiles();
      renderAllViewports();
    });
    document.getElementById("btn-flip-ab").addEventListener("click", () => swapAbSources());

    document.getElementById("select-pipeline-source").addEventListener("change", (ev) => {
      state.pipelineSourceId = ev.target.value;
      state.loupeSourceId = ev.target.value;
      document.getElementById("select-loupe-source").value = ev.target.value;
      prefetchDevTensorsForCurrentFrame();
      rebuildTiles();
      renderAll();
    });
    document.getElementById("select-pipeline-slot6").addEventListener("change", (ev) => {
      state.pipelineSlot6 = ev.target.value;
      clearDerivedCaches();
      syncToolbarVisibility();
      rebuildTiles();
      renderAllViewports();
    });

    document.getElementById("select-layer").addEventListener("change", (ev) => {
      state.layer = ev.target.value;
      if (isDevLayer(state.layer)) {
        prefetchDevTensorsForCurrentFrame();
      }
      clearDerivedCaches();
      renderAll();
    });
    document.getElementById("select-compare-ref").addEventListener("change", (ev) => {
      state.compareRefId = ev.target.value;
      clearDerivedCaches();
      renderAll();
    });
    document.getElementById("select-error-mode").addEventListener("change", (ev) => {
      state.errorMode = ev.target.value;
      clearDerivedCaches();
      renderAll();
    });
    document.getElementById("select-flicker-mode").addEventListener("change", (ev) => {
      state.flickerMode = ev.target.value;
      clearDerivedCaches();
      renderAll();
    });

    // Dev Inspector toolbar bindings
    document.getElementById("slider-dev-ev").addEventListener("input", (ev) => {
      state.devEv = Number(ev.target.value);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
      renderInspector();
    });
    document.getElementById("select-dev-curve").addEventListener("change", (ev) => {
      state.devCurve = ev.target.value;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
    });
    document.getElementById("btn-dev-nan").addEventListener("click", () => {
      state.devShowNan = !state.devShowNan;
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
    });
    document.getElementById("select-dev-depth-mode").addEventListener("change", (ev) => {
      state.devDepthMode = ev.target.value;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
    });
    document.getElementById("select-dev-depth-cmap").addEventListener("change", (ev) => {
      state.devDepthCmap = ev.target.value;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
    });
    document.getElementById("slider-dev-mv-scale").addEventListener("input", (ev) => {
      state.devMvScalePx = Number(ev.target.value);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
    });
    document.getElementById("btn-dev-quiver").addEventListener("click", () => {
      state.devShowQuiver = !state.devShowQuiver;
      syncToolbarVisibility();
      renderAllViewports();
    });
    document.getElementById("select-dev-warp-src").addEventListener("change", (ev) => {
      state.devWarpSource = ev.target.value;
      clearDerivedCaches();
      renderAllViewports();
    });
    document.getElementById("slider-dev-warp-gain").addEventListener("input", (ev) => {
      state.devWarpGain = Number(ev.target.value);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
    });
    document.getElementById("btn-dev-padding").addEventListener("click", togglePaddingView);
    document.getElementById("btn-include-warmup").addEventListener("click", toggleWarmupTimeline);

    for (const btn of document.querySelectorAll("#inspector-tabs .seg-btn")) {
      btn.addEventListener("click", () => {
        state.inspectorTab = btn.dataset.tab;
        syncInspectorTabs();
        if (state.inspectorTab === "metadata") {
          renderDevMetadataPanel();
        }
      });
    }

    document.getElementById("slider-threshold").addEventListener("input", (ev) => {
      state.threshold = Number(ev.target.value);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
      renderInspector();
    });
    document.getElementById("btn-msaa-floor").addEventListener("click", () => {
      let floorVal = 0.02;
      for (const r of state.runs) {
        const sc = getScenarioEntry(r, state.selectedScenarioKey);
        if (sc?.scalars?.msaa_vs_reference_edge_rmse) {
          floorVal = sc.scalars.msaa_vs_reference_edge_rmse;
          break;
        }
      }
      state.threshold = Math.min(0.15, Math.max(0, floorVal));
      document.getElementById("slider-threshold").value = String(state.threshold);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
      renderInspector();
    });

    document.getElementById("slider-gain").addEventListener("input", (ev) => {
      state.gain = Number(ev.target.value);
      clearDerivedCaches();
      syncToolbarVisibility();
      renderAllViewports();
      renderInspector();
    });

    document.getElementById("select-mask").addEventListener("change", (ev) => {
      state.maskMode = ev.target.value;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
    });

    for (const btn of document.querySelectorAll("#zoom-buttons .seg-btn")) {
      btn.addEventListener("click", () => {
        state.zoomMode = Number(btn.dataset.zoom);
        if (state.zoomMode === 0) {
          state.centerX = 0.5;
          state.centerY = 0.5;
        }
        syncZoomButtons();
        renderAllViewports();
      });
    }
    document.getElementById("btn-reset-view").addEventListener("click", () => {
      state.zoomMode = 0;
      state.centerX = 0.5;
      state.centerY = 0.5;
      state.splitRatio = 0.5;
      syncZoomButtons();
      renderAllViewports();
    });

    for (const pill of document.querySelectorAll("#category-filters .pill-btn")) {
      pill.addEventListener("click", () => {
        state.categoryFilter = pill.dataset.cat;
        for (const p of document.querySelectorAll("#category-filters .pill-btn")) {
          p.classList.toggle("active", p === pill);
        }
        renderScenarioSidebar();
      });
    }
    document.getElementById("select-scenario-sort").addEventListener("change", (ev) => {
      state.scenarioSort = ev.target.value;
      renderScenarioSidebar();
    });

    // Transport controls
    document.getElementById("btn-first").addEventListener("click", () => setFrame(0));
    document.getElementById("btn-prev").addEventListener("click", () => stepFrame(-1));
    document.getElementById("btn-play").addEventListener("click", () => {
      state.playing = !state.playing;
      state.lastTickMs = performance.now();
      syncFrameControls();
    });
    document.getElementById("btn-next").addEventListener("click", () => stepFrame(1));
    document.getElementById("btn-last").addEventListener("click", () => setFrame(state.frameCount - 1));
    document.getElementById("slider-frame").addEventListener("input", (ev) => {
      state.playing = false;
      setFrame(Number(ev.target.value));
    });
    document.getElementById("select-loop-mode").addEventListener("change", (ev) => {
      state.loopMode = ev.target.value;
    });
    document.getElementById("select-fps").addEventListener("change", (ev) => {
      state.fps = Number(ev.target.value);
    });
    document.getElementById("select-chart-metric").addEventListener("change", (ev) => {
      state.chartMetric = ev.target.value;
      renderTimelineChart();
      renderAllViewports();
    });

    // Timeline chart click & drag scrubbing
    const chartCanvas = document.getElementById("timeline-chart");
    let scrubbingChart = false;
    const scrubFromChartEvent = (ev) => {
      const b = chartCanvas.getBoundingClientRect();
      const padL = 52;
      const padR = 14;
      const plotW = Math.max(10, b.width - padL - padR);
      const u = Math.min(1, Math.max(0, (ev.clientX - b.left - padL) / plotW));
      const k = Math.round(u * Math.max(0, state.frameCount - 1));
      state.playing = false;
      setFrame(k);
    };
    chartCanvas.addEventListener("pointerdown", (ev) => {
      scrubbingChart = true;
      chartCanvas.setPointerCapture(ev.pointerId);
      scrubFromChartEvent(ev);
    });
    chartCanvas.addEventListener("pointermove", (ev) => {
      if (scrubbingChart) scrubFromChartEvent(ev);
    });
    chartCanvas.addEventListener("pointerup", () => {
      scrubbingChart = false;
    });

    document.getElementById("select-loupe-source").addEventListener("change", (ev) => {
      state.loupeSourceId = ev.target.value;
      renderInspector();
      if (state.inspectorTab === "metadata") {
        renderDevMetadataPanel();
      }
    });
    document.getElementById("btn-unpin").addEventListener("click", () => {
      state.pinnedPixel = null;
      renderAllViewports();
      renderInspector();
    });

    window.addEventListener("resize", () => renderAll());
    window.addEventListener("keydown", handleKeyDown);
  }

  function swapAbSources() {
    if (state.layout === "split") {
      const tmp = state.splitSourceA;
      state.splitSourceA = state.splitSourceB;
      state.splitSourceB = tmp;
      document.getElementById("select-split-a").value = state.splitSourceA;
      document.getElementById("select-split-b").value = state.splitSourceB;
      rebuildTiles();
      renderAllViewports();
    } else {
      if (state.layout !== "flip") {
        state.layout = "flip";
        syncToolbarVisibility();
      }
      const next = state.flipAltSource || state.runs[1]?.id || REF_SOURCE_ID;
      state.flipAltSource = state.flipSource;
      state.flipSource = next;
      document.getElementById("select-flip-source").value = state.flipSource;
      rebuildTiles();
      renderAllViewports();
    }
  }

  function handleKeyDown(ev) {
    const tag = ev.target?.tagName;
    if (tag === "INPUT" || tag === "SELECT" || tag === "TEXTAREA") {
      if (ev.key !== "Escape") return;
    }

    if (ev.key === "Escape") {
      document.getElementById("shortcuts-modal").classList.add("hidden");
      return;
    }
    if (ev.key === "?") {
      document.getElementById("shortcuts-modal").classList.toggle("hidden");
      return;
    }
    if (ev.key === " ") {
      ev.preventDefault();
      state.playing = !state.playing;
      state.lastTickMs = performance.now();
      syncFrameControls();
      return;
    }
    if (ev.key === "ArrowLeft") {
      ev.preventDefault();
      state.playing = false;
      stepFrame(-1);
      return;
    }
    if (ev.key === "ArrowRight") {
      ev.preventDefault();
      state.playing = false;
      stepFrame(1);
      return;
    }
    if (ev.key === "Home") {
      ev.preventDefault();
      setFrame(0);
      return;
    }
    if (ev.key === "End") {
      ev.preventDefault();
      setFrame(state.frameCount - 1);
      return;
    }
    if (ev.key === "0") {
      state.zoomMode = 0;
      state.centerX = 0.5;
      state.centerY = 0.5;
      syncZoomButtons();
      renderAllViewports();
      return;
    }

    const lower = ev.key.toLowerCase();
    if (lower === "g") {
      state.layout = "grid";
      syncToolbarVisibility();
      rebuildTiles();
      renderAllViewports();
    } else if (lower === "s") {
      state.layout = "split";
      syncToolbarVisibility();
      rebuildTiles();
      renderAllViewports();
    } else if (lower === "f") {
      state.layout = "flip";
      syncToolbarVisibility();
      rebuildTiles();
      renderAllViewports();
    } else if (lower === "p") {
      if (hasAnyActiveDevManifest()) {
        state.layout = "pipeline";
        prefetchDevTensorsForCurrentFrame();
        syncToolbarVisibility();
        rebuildTiles();
        renderAllViewports();
        renderInspector();
      }
    } else if (lower === "w") {
      toggleWarmupTimeline();
    } else if (lower === "v") {
      togglePaddingView();
    } else if (lower === "b") {
      swapAbSources();
    } else if (lower === "r") {
      state.layout = "flip";
      state.flipAltSource = state.flipSource;
      state.flipSource = REF_SOURCE_ID;
      document.getElementById("select-flip-source").value = REF_SOURCE_ID;
      syncToolbarVisibility();
      rebuildTiles();
      renderAllViewports();
    } else if (lower === "e") {
      state.layer = state.layer === "heatmap" ? "capture" : "heatmap";
      document.getElementById("select-layer").value = state.layer;
      clearDerivedCaches();
      renderAll();
    } else if (lower === "m") {
      const order = ["off", "outline", "gate"];
      state.maskMode = order[(order.indexOf(state.maskMode) + 1) % order.length];
      document.getElementById("select-mask").value = state.maskMode;
      clearDerivedCaches();
      renderAllViewports();
      renderInspector();
    } else if (ev.key >= "1" && ev.key <= "9") {
      const idx = Number(ev.key) - 1;
      if (idx < state.runs.length) {
        const chosen = state.runs[idx].id;
        if (state.layout === "flip") {
          state.flipAltSource = state.flipSource;
          state.flipSource = chosen;
          document.getElementById("select-flip-source").value = chosen;
          state.loupeSourceId = chosen;
          document.getElementById("select-loupe-source").value = chosen;
          rebuildTiles();
          renderAllViewports();
          renderInspector();
        } else {
          if (state.enabledRunIds.has(chosen) && state.enabledRunIds.size > 1) {
            state.enabledRunIds.delete(chosen);
          } else {
            state.enabledRunIds.add(chosen);
          }
          renderRunPillsAndScorecard();
          rebuildTiles();
          renderAll();
        }
      }
    }
  }

  async function init() {
    bindUiControls();
    try {
      const resp = await fetch("/api/manifest", { cache: "no-store" });
      if (!resp.ok) {
        throw new Error(`HTTP ${resp.status}`);
      }
      const manifest = await resp.json();
      state.manifest = manifest;
      state.runs = manifest.runs || [];
      for (const r of state.runs) {
        state.runsById.set(r.id, r);
        state.enabledRunIds.add(r.id);
      }
      // If >=3 runs loaded, default to hiding Reference tile in Grid so engines fit comfortably
      if (state.runs.length >= 3) {
        state.showReferenceInGrid = false;
      }

      populateSourceSelects();
      renderRunPillsAndScorecard();

      // Auto-expand scorecard if benchmark_summaries exist across >=2 runs
      if (
        state.runs.length >= 2 &&
        state.runs.some((r) => Array.isArray(r.benchmark_summaries) && r.benchmark_summaries.length > 0)
      ) {
        document.getElementById("scorecard-drawer").classList.remove("hidden");
        document.getElementById("btn-scorecard").classList.add("active");
      }

      const firstScenario = manifest.scenarios?.[0]?.key || null;
      if (firstScenario) {
        selectScenario(firstScenario);
      } else {
        document.getElementById("tiles-container").replaceChildren(
          el("div", { className: "empty-state", textContent: "No scenarios found in loaded runs." })
        );
      }
    } catch (_err) {
      document.getElementById("tiles-container").replaceChildren(
        el("div", { className: "empty-state", textContent: "Failed to load /api/manifest from taa_viewer.py." })
      );
    }

    requestAnimationFrame(tickPlayback);
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
