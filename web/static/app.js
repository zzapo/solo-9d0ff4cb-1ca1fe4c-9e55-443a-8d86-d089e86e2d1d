// 融冰试算前端：提交参数、渲染双分辨率表格与细档融深曲线
const form = document.getElementById("calc-form");
const statusEl = document.getElementById("status");
const runBtn = document.getElementById("run-btn");
const qBox = document.getElementById("qualified-box");
const qChips = document.getElementById("qualified-chips");
const qNote = document.getElementById("qualified-note");

function setStatus(msg, isError = false) {
  statusEl.textContent = msg || "";
  statusEl.classList.toggle("error", !!isError);
}

function renderTable(tbodyId, rows, targetLo, targetHi) {
  const tbody = document.querySelector(`#${tbodyId} tbody`);
  tbody.innerHTML = "";
  for (const r of rows) {
    const tr = document.createElement("tr");
    if (r.qualified) tr.classList.add("qualified");
    const inBand = r.final_depth_mm >= targetLo && r.final_depth_mm <= targetHi;
    tr.innerHTML = `
      <td>${r.cutoff_s}</td>
      <td>${r.final_depth_mm.toFixed(4)}</td>
      <td>${r.front_at_end_mm.toFixed(4)}</td>
      <td class="verdict ${r.qualified ? "ok" : "no"}">
        ${r.qualified ? "✓ 合格" : (inBand ? "区间内" : "—")}
      </td>`;
    tbody.appendChild(tr);
  }
}

function renderQualified(data) {
  const qs = data.qualified_cutoffs_s || [];
  qChips.innerHTML = "";
  if (!qs.length) {
    const span = document.createElement("span");
    span.className = "chip empty";
    span.textContent = "无合格档位";
    qChips.appendChild(span);
    qNote.textContent = "当前参数下没有任何档位的最终融深落入目标区间，请调整板温或目标范围。";
  } else {
    for (const t of qs) {
      const span = document.createElement("span");
      span.className = "chip";
      span.textContent = `${t} s`;
      qChips.appendChild(span);
    }
    qNote.textContent =
      `共 ${qs.length} 个合格档位（细档 dx=${data.fine.dx_mm} mm 判定），` +
      "试验员按这些档位给定时器选档；断电后槽内热水继续融冰的最终融深已计入。";
  }
  qBox.classList.remove("hidden");
}

// 细档融深曲线，含目标区间带
function drawChart(fine, targetLo, targetHi) {
  const cv = document.getElementById("chart");
  const ctx = cv.getContext("2d");
  const W = cv.width, H = cv.height;
  const pad = { l: 64, r: 24, t: 24, b: 48 };
  ctx.clearRect(0, 0, W, H);

  const xs = fine.rows.map(r => r.cutoff_s);
  const ys = fine.rows.map(r => r.final_depth_mm);
  const xMin = Math.min(...xs), xMax = Math.max(...xs);
  const yMin = 0;
  const yMax = Math.max(...ys, targetHi) * 1.08;
  const X = x => pad.l + (x - xMin) / (xMax - xMin) * (W - pad.l - pad.r);
  const Y = y => H - pad.b - (y - yMin) / (yMax - yMin) * (H - pad.t - pad.b);

  // 网格与坐标轴
  ctx.strokeStyle = "#e3e7ee"; ctx.lineWidth = 1;
  ctx.fillStyle = "#5b6675"; ctx.font = "12px sans-serif";
  const yTicks = 5;
  for (let i = 0; i <= yTicks; i++) {
    const yv = yMin + (yMax - yMin) * i / yTicks;
    ctx.beginPath(); ctx.moveTo(pad.l, Y(yv)); ctx.lineTo(W - pad.r, Y(yv)); ctx.stroke();
    ctx.fillText(yv.toFixed(1), 12, Y(yv) + 4);
  }
  for (const x of xs) {
    ctx.fillText(String(x), X(x) - 10, H - pad.b + 20);
  }
  ctx.fillText("断电时刻 (s)", W / 2 - 40, H - 8);
  ctx.save();
  ctx.translate(18, H / 2 + 30); ctx.rotate(-Math.PI / 2);
  ctx.fillText("最终融深 (mm)", 0, 0); ctx.restore();

  // 目标区间带
  ctx.fillStyle = "rgba(255, 209, 102, 0.35)";
  ctx.fillRect(pad.l, Y(targetHi), W - pad.l - pad.r, Y(targetLo) - Y(targetHi));
  ctx.strokeStyle = "#d9a441"; ctx.setLineDash([6, 5]);
  ctx.beginPath(); ctx.moveTo(pad.l, Y(targetLo)); ctx.lineTo(W - pad.r, Y(targetLo)); ctx.stroke();
  ctx.beginPath(); ctx.moveTo(pad.l, Y(targetHi)); ctx.lineTo(W - pad.r, Y(targetHi)); ctx.stroke();
  ctx.setLineDash([]);
  ctx.fillStyle = "#9a6a12";
  ctx.fillText(`目标 ${targetLo}–${targetHi} mm`, W - pad.r - 150, Y(targetHi) - 6);

  // 融深折线
  ctx.strokeStyle = "#0f5a8f"; ctx.lineWidth = 2.5;
  ctx.beginPath();
  ys.forEach((y, i) => { i ? ctx.lineTo(X(xs[i]), Y(y)) : ctx.moveTo(X(xs[i]), Y(y)); });
  ctx.stroke();
  // 数据点，合格点绿色
  ys.forEach((y, i) => {
    const ok = fine.rows[i].qualified;
    ctx.fillStyle = ok ? "#1d7a3d" : "#0f5a8f";
    ctx.beginPath(); ctx.arc(X(xs[i]), Y(y), ok ? 6 : 4, 0, Math.PI * 2); ctx.fill();
    if (ok) {
      ctx.strokeStyle = "#fff"; ctx.lineWidth = 1.5; ctx.stroke();
    }
  });
}

async function calculate() {
  runBtn.disabled = true;
  setStatus("计算中（细档较耗时，约数秒）…");
  const payload = Object.fromEntries(new FormData(form).entries());
  for (const k of Object.keys(payload)) payload[k] = Number(payload[k]);
  try {
    const resp = await fetch("/api/calc", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    const data = await resp.json();
    if (!resp.ok) throw new Error(data.error || `HTTP ${resp.status}`);

    document.getElementById("coarse-dx").textContent = `dx = ${data.coarse.dx_mm} mm`;
    document.getElementById("fine-dx").textContent = `dx = ${data.fine.dx_mm} mm`;
    renderTable("coarse-table", data.coarse.rows, payload.targetLo, payload.targetHi);
    renderTable("fine-table", data.fine.rows, payload.targetLo, payload.targetHi);
    renderQualified(data);
    drawChart(data.fine, payload.targetLo, payload.targetHi);
    setStatus(`完成：细档 ${data.fine.steps_per_case} 步/档，共 ${data.fine.row_count} 档。`);
  } catch (err) {
    setStatus(err.message, true);
  } finally {
    runBtn.disabled = false;
  }
}

form.addEventListener("submit", (e) => { e.preventDefault(); calculate(); });
// 首次进入自动试算默认工况
calculate();
