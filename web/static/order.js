// 冰砖工单前端：新建/恢复、无副作用预演、推进、回退初态/历史步、
// 两档结果表格与判定展示。所有状态以服务端落盘工单为准。
"use strict";

const $ = (id) => document.getElementById(id);

const els = {
  setupForm: $("setup-form"),
  createBtn: $("create-btn"),
  resumeBtn: $("resume-btn"),
  setupStatus: $("setup-status"),
  idBadge: $("order-id-badge"),
  statusTag: $("order-status-tag"),
  bannerPanel: $("banner-panel"),
  banner: $("order-banner"),
  rollbackButtons: $("rollback-buttons"),
  stepForm: $("step-form"),
  previewBtn: $("preview-btn"),
  advanceBtn: $("advance-btn"),
  stepStatus: $("step-status"),
  nextStepTag: $("next-step-tag"),
  previewBox: $("preview-box"),
  previewContent: $("preview-content"),
  previewStepTag: $("preview-step-tag"),
  tbody: $("order-tbody"),
};

const state = { order: null, busy: false, lastError: null };

const VERDICT_META = {
  core_kept: { zh: "留芯", cls: "badge-core", row: "row-kept" },
  residual_will_break: { zh: "余热将穿", cls: "badge-will", row: "row-will" },
  penetrated: { zh: "已融穿", cls: "badge-broken", row: "row-penetrated" },
};

function setStatus(el, msg, isError) {
  el.textContent = msg || "";
  el.classList.toggle("error", !!isError);
}

function fmt(x, digits = 3) {
  if (x === null || x === undefined || Number.isNaN(x)) return "—";
  if (typeof x === "string") return x;
  const ax = Math.abs(x);
  if (ax !== 0 && (ax < 1e-4 || ax >= 1e5)) return x.toExponential(2);
  return Number(x).toFixed(digits);
}

function fmtTime(x) {
  if (x === null || x === undefined || x < 0) return "—";
  return fmt(x, 2);
}

async function api(path, options = {}) {
  const resp = await fetch(path, {
    headers: { "Content-Type": "application/json" },
    ...options,
  });
  let data = null;
  try { data = await resp.json(); } catch (_) { /* 非 JSON */ }
  if (!resp.ok || (data && data.ok === false)) {
    const msg = (data && data.error) || `HTTP ${resp.status}`;
    const err = new Error(msg);
    err.data = data;
    err.status = resp.status;
    throw err;
  }
  return data;
}

function boundaryText(b) {
  if (!b) return "—";
  if (b.mode === "adiabatic" || b.kind === 1 || b.adiabatic) return "断电绝热";
  const t = b.T_c ?? b.T ?? 0;
  return `${fmt(t, 1)}℃ 定温`;
}

function gridCell(g, key, digits) {
  if (!g) return '<td class="num muted">—</td>';
  const v = g[key];
  return `<td class="num">${fmt(v, digits)}</td>`;
}

function verdictBadge(code, zh) {
  const meta = VERDICT_META[code] || { zh: zh || code || "—", cls: "badge-core" };
  return `<span class="v ${meta.cls} verdict-cell">${meta.zh}</span>`;
}

function renderAll() {
  const o = state.order;
  if (!o) {
    els.idBadge.textContent = "未创建";
    els.statusTag.textContent = "—";
    els.bannerPanel.classList.add("hidden");
    els.nextStepTag.textContent = "请先新建工单";
    els.tbody.innerHTML = '<tr><td colspan="14" class="empty-row">尚无已推进步骤</td></tr>';
    syncComposer();
    return;
  }

  els.idBadge.textContent = o.id;
  const sealed = o.status === "sealed";
  els.statusTag.textContent = sealed ? "已封单" : `进行中 · 第 ${o.current_step} 步`;
  els.statusTag.style.background = sealed ? "#b42318" : "var(--accent)";

  // 横幅
  els.bannerPanel.classList.remove("hidden");
  if (sealed) {
    els.banner.className = "banner sealed";
    els.banner.innerHTML =
      `⛔ 工单已融穿封单：细档累计融穿时刻 <b>${fmtTime(o.sealed_at_s)}</b> s。` +
      `禁止继续推进；请在下方回退到未穿历史步（如第 ${Math.max(0, o.current_step - 1)} 步或首步后）重开。`;
  } else {
    els.banner.className = "banner active";
    const last = o.steps && o.steps.length ? o.steps[o.steps.length - 1] : null;
    const cum = last ? last.result.cumulative_time_s : 0;
    els.banner.innerHTML =
      `✅ 工单进行中：已完成 <b>${o.current_step}</b> 步，两档名义累计时刻 ` +
      `<b>${fmt(cum, 2)}</b> s。回退到任一历史步后可改参数重开分支。`;
  }

  // 回退按钮
  renderRollbackButtons(o);

  // 表格
  renderTable(o);

  els.nextStepTag.textContent = sealed ? "封单中（仅可预演/回退）" : `第 ${o.current_step + 1} 步`;
  syncComposer();
}

function renderRollbackButtons(o) {
  const btns = [];
  btns.push(`<button type="button" data-to="0" ${o.current_step === 0 ? "disabled" : ""}>回退至初态</button>`);
  for (let k = 1; k <= o.current_step; ++k) {
    btns.push(`<button type="button" data-to="${k}">回退到第 ${k} 步后</button>`);
  }
  els.rollbackButtons.innerHTML = btns.join("");
  els.rollbackButtons.querySelectorAll("button[data-to]").forEach((b) => {
    b.addEventListener("click", () => doRollback(Number(b.dataset.to)));
  });
}

function renderTable(o) {
  const steps = o.steps || [];
  if (!steps.length) {
    els.tbody.innerHTML = '<tr><td colspan="14" class="empty-row">尚无已推进步骤</td></tr>';
    return;
  }
  const rows = steps.map((st) => {
    const r = st.result || {};
    const c = r.coarse || {}, f = r.fine || {};
    const meta = VERDICT_META[r.verdict] || VERDICT_META.core_kept;
    const pen = f.penetration_time_s ?? r.penetration_time_s;
    return `<tr class="${meta.row}">
      <td><b>${st.index}</b></td>
      <td class="cfg">${boundaryText(st.left)}</td>
      <td class="cfg">${boundaryText(st.right)}</td>
      <td class="num">${fmt(st.duration_s, 1)}</td>
      <td class="num">${fmt(c.cumulative_time_s, 2)}</td>
      <td class="num">${fmt(f.cumulative_time_s, 2)}</td>
      ${gridCell(c, "core_thickness_mm", 3)}
      ${gridCell(f, "core_thickness_mm", 3)}
      ${gridCell(c, "equilibrium_core_mm", 3)}
      ${gridCell(f, "equilibrium_core_mm", 3)}
      ${gridCell(c, "equilibrium_mean_temp_c", 2)}
      ${gridCell(f, "equilibrium_mean_temp_c", 2)}
      <td>${verdictBadge(r.verdict, r.verdict_zh)}</td>
      <td class="num ${pen != null && pen >= 0 ? "error-text" : "muted"}">${fmtTime(pen)}</td>
    </tr>`;
  });
  els.tbody.innerHTML = rows.join("");
}

function renderPreview(result) {
  if (!result) { els.previewBox.classList.add("hidden"); return; }
  els.previewBox.classList.remove("hidden");
  els.previewStepTag.textContent = `假设第 ${result.index} 步 · 累计 ${fmt(result.cumulative_time_s, 2)} s`;
  const col = (title, g) => `
    <div class="preview-col">
      <h4>${title}（dx=${fmt(g.dx_mm, 4)} mm，${g.cell_count} 节点，${g.substeps} 子步）</h4>
      <div class="kv">
        <span class="k">步末冰芯厚</span><span class="v">${fmt(g.core_thickness_mm)} mm</span>
        <span class="k">网格锁定芯厚</span><span class="v">${fmt(g.core_locked_mm)} mm</span>
        <span class="k">终态冰芯厚</span><span class="v">${fmt(g.equilibrium_core_mm)} mm</span>
        <span class="k">终态均温</span><span class="v">${fmt(g.equilibrium_mean_temp_c, 2)} ℃</span>
        <span class="k">能量当量融深</span><span class="v">${fmt(g.energy_depth_mm)} mm</span>
        <span class="k">判定</span><span class="v">${verdictBadge(g.verdict, g.verdict_zh)}</span>
        <span class="k">累计融穿时刻</span><span class="v">${fmtTime(g.penetration_time_s)} s</span>
      </div>
    </div>`;
  els.previewContent.innerHTML =
    `<div class="preview-grid">${col("粗档", result.coarse || {})}${col("细档（判定档）", result.fine || {})}</div>`;
}

function syncComposer() {
  const sealed = state.order && state.order.status === "sealed";
  els.advanceBtn.disabled = !!sealed || state.busy;
  els.previewBtn.disabled = state.busy;
  els.createBtn.disabled = state.busy;
  els.resumeBtn.disabled = state.busy;
  document.querySelectorAll(".plate-temp").forEach((inp) => {
    const radio = inp.closest(".plate-box").querySelector('input[type=radio][value=temp]');
    inp.disabled = !radio.checked;
  });
  document.querySelectorAll(".plate-box").forEach((box) => {
    const tempRadio = box.querySelector('input[type=radio][value=temp]');
    box.classList.toggle("radio-off", !tempRadio.checked);
  });
}

function readSetup() {
  const fd = new FormData(els.setupForm);
  const num = (k, d) => { const v = Number(fd.get(k)); return Number.isFinite(v) ? v : d; };
  return {
    title: "双板夹持冰砖工单",
    config: {
      thickness_mm: num("thickness_mm", 6),
      dx_coarse_mm: num("dx_coarse_mm", 0.05),
      dx_fine_mm: num("dx_fine_mm", 0.005),
      alpha: num("alpha", 0.14),
      c: num("c", 4.2),
      latent: num("latent", 334),
    },
  };
}

function readStep() {
  const fd = new FormData(els.stepForm);
  const boundary = (modeKey, tKey) => {
    const mode = fd.get(modeKey);
    if (mode === "adiabatic") return { mode: "adiabatic", kind: 1 };
    return { mode: "temp", kind: 0, T_c: Number(fd.get(tKey)) };
  };
  return {
    step: {
      left: boundary("left_mode", "left_T"),
      right: boundary("right_mode", "right_T"),
      duration_s: Number(fd.get("duration_s")),
    },
  };
}

async function loadOrder(id, silent) {
  try {
    const data = await api(`/api/orders/${encodeURIComponent(id)}`);
    state.order = data.order;
    renderAll();
    return state.order;
  } catch (err) {
    if (!silent) setStatus(els.setupStatus, `加载工单失败：${err.message}`, true);
    throw err;
  }
}

async function createOrder() {
  if (state.busy) return;
  state.busy = true; syncComposer();
  setStatus(els.setupStatus, "正在创建工单…");
  try {
    const payload = readSetup();
    const data = await api("/api/orders", { method: "POST", body: JSON.stringify(payload) });
    state.order = data.order;
    renderAll();
    renderPreview(null);
    setStatus(els.setupStatus, `工单 ${state.order.id} 已创建（状态已持久化）。`, false);
    setStatus(els.stepStatus, "可设置首步并预演或推进。", false);
  } catch (err) {
    setStatus(els.setupStatus, `创建被拒收：${err.message}（现态未变）`, true);
  } finally {
    state.busy = false; syncComposer();
  }
}

async function resumeLatest() {
  if (state.busy) return;
  state.busy = true; syncComposer();
  setStatus(els.setupStatus, "正在恢复服务端最近工单…");
  try {
    const data = await api("/api/orders");
    const orders = data.orders || [];
    if (!orders.length) {
      setStatus(els.setupStatus, "服务端暂无工单，请先“新建工单”。", true);
      return;
    }
    await loadOrder(orders[0].id);
    setStatus(els.setupStatus, `已恢复工单 ${state.order.id}（重启不丢）。`, false);
  } catch (err) {
    setStatus(els.setupStatus, `恢复失败：${err.message}`, true);
  } finally {
    state.busy = false; syncComposer();
  }
}

async function doPreview() {
  if (!state.order || state.busy) return;
  state.busy = true; syncComposer();
  setStatus(els.stepStatus, "预演计算中（细档约 1–2 秒）…");
  try {
    const payload = readStep();
    const data = await api(`/api/orders/${encodeURIComponent(state.order.id)}/preview`, {
      method: "POST", body: JSON.stringify(payload),
    });
    renderPreview(data.result);
    setStatus(els.stepStatus, "预演完成：未写入工单现态。", false);
  } catch (err) {
    setStatus(els.stepStatus, `预演被拒收：${err.message}`, true);
  } finally {
    state.busy = false; syncComposer();
  }
}

async function doAdvance() {
  if (!state.order || state.busy) return;
  if (state.order.status === "sealed") {
    setStatus(els.stepStatus, "工单已融穿封单，请先回退到未穿历史步。", true);
    return;
  }
  state.busy = true; syncComposer();
  setStatus(els.stepStatus, "推进求解中（两档网格，细档较耗时）…");
  try {
    const payload = readStep();
    const data = await api(`/api/orders/${encodeURIComponent(state.order.id)}/advance`, {
      method: "POST", body: JSON.stringify(payload),
    });
    state.order = data.order;
    renderAll();
    renderPreview(null);
    const f = data.result && data.result.fine;
    const verdict = f ? f.verdict_zh : "";
    const pen = f && f.penetration_time_s != null && f.penetration_time_s >= 0
      ? `，累计融穿 ${fmt(f.penetration_time_s, 2)}s` : "";
    setStatus(els.stepStatus, `第 ${data.result.index} 步已推进并落盘：细档判定「${verdict}」${pen}。`,
      state.order.status === "sealed");
  } catch (err) {
    setStatus(els.stepStatus, `推进被拒收/出错：${err.message}（现态未改，已重新加载服务端状态）`, true);
    try { await loadOrder(state.order.id, true); } catch (_) { /* 保留提示 */ }
  } finally {
    state.busy = false; syncComposer();
  }
}

async function doRollback(to) {
  if (!state.order || state.busy) return;
  state.busy = true; syncComposer();
  setStatus(els.stepStatus, `正在回退到第 ${to} 步…`);
  try {
    const data = await api(`/api/orders/${encodeURIComponent(state.order.id)}/rollback`, {
      method: "POST", body: JSON.stringify({ to_step: to }),
    });
    state.order = data.order;
    renderAll();
    renderPreview(null);
    setStatus(els.stepStatus,
      to === 0 ? "已回退至初态（h 场全零），可重新设置首步。"
               : `已回退到第 ${to} 步之后，工单重开；可修改下一步参数后推进。`, false);
  } catch (err) {
    setStatus(els.stepStatus, `回退被拒收：${err.message}（现态未改）`, true);
    try { await loadOrder(state.order.id, true); } catch (_) {}
  } finally {
    state.busy = false; syncComposer();
  }
}

// 事件绑定
els.setupForm.addEventListener("submit", (e) => { e.preventDefault(); createOrder(); });
els.resumeBtn.addEventListener("click", resumeLatest);
els.previewBtn.addEventListener("click", doPreview);
els.stepForm.addEventListener("submit", (e) => { e.preventDefault(); doAdvance(); });

document.querySelectorAll('input[name="left_mode"], input[name="right_mode"]').forEach((r) => {
  r.addEventListener("change", syncComposer);
});

// 启动：自动恢复最近工单（等价于重启不丢的首次打开）
(async function init() {
  syncComposer();
  try {
    const data = await api("/api/orders");
    const orders = data.orders || [];
    if (orders.length) {
      await loadOrder(orders[0].id, true);
      setStatus(els.setupStatus, `已自动恢复最近工单 ${state.order.id}。`, false);
    } else {
      setStatus(els.setupStatus, "请设置砖厚与两档网格后点击“新建工单”（默认即验收 6mm / 0.05 / 0.005）。");
    }
  } catch (err) {
    setStatus(els.setupStatus, `服务连接失败：${err.message}`, true);
  }
})();
