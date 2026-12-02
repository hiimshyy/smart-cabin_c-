(() => {
  const state = {
    tab: "people",
    page: 0,
    limit: 80,
    clusters: [],
    total: 0,
    residents: [],
    merges: [],
    mergeCursor: 0,
    residentSuggestions: [],
    currentCluster: null,
    selectedSplitVisitors: new Set(),
    lastBenchMarkdown: "",
  };

  const $ = (sel) => document.querySelector(sel);
  const $$ = (sel) => Array.from(document.querySelectorAll(sel));

  async function api(url, opts = {}) {
    const res = await fetch(url, {
      headers: { "Content-Type": "application/json" },
      ...opts,
    });
    if (!res.ok) {
      let msg = `HTTP ${res.status}`;
      try {
        const j = await res.json();
        if (j.error) msg = j.error;
      } catch (_) {}
      throw new Error(msg);
    }
    return res.json();
  }

  let toastTimer = null;
  function toast(msg) {
    const el = $("#toast");
    el.textContent = msg;
    el.classList.remove("hidden");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.add("hidden"), 2600);
  }

  function esc(s) {
    return String(s ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function fmtTime(ms) {
    if (!ms) return "-";
    const d = new Date(Number(ms));
    const pad = (n) => String(n).padStart(2, "0");
    return `${pad(d.getDate())}/${pad(d.getMonth() + 1)} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
  }

  async function loadSummary() {
    const data = await api("/api/summary");
    const m = data.meta || {};
    const s = data.stats || {};
    if (m.threshold !== undefined) {
      $("#thr-slider").value = Number(m.threshold).toFixed(2);
      $("#thr-val").textContent = Number(m.threshold).toFixed(2);
    }
    if (m.min_sharpness !== undefined) {
      $("#min-sharpness").value = String(Math.round(Number(m.min_sharpness)));
    }
    if (m.min_quality !== undefined) {
      const qv = Number(m.min_quality);
      $("#min-quality").value = qv > 0 ? qv.toFixed(2) : "0";
    }
    if (m.min_det_score !== undefined) {
      const dv = Number(m.min_det_score);
      $("#min-det-score").value = dv > 0 ? dv.toFixed(2) : "0";
    }
    if (m.since_date !== undefined) {
      $("#since-date").value = m.since_date || "";
    }
    $("#badge-people").textContent = m.cluster_count ?? 0;
    $("#badge-residents").textContent = s.residents_count ?? 0;
    $("#summary-bar").innerHTML = `
      <span>Cư dân (residents.db): <strong>${s.residents_count ?? 0}</strong></span>
      <span>Visitors gốc: <strong>${m.visitor_count ?? 0}</strong></span>
      <span>Sau gom cụm: <strong>${m.cluster_count ?? 0}</strong> (≥2 lượt: <strong>${s.multi_trip_clusters ?? 0}</strong>)</span>
      <span>Đã đặt tên: <strong>${s.named_clusters ?? 0}</strong> · Đã xác nhận: <strong>${s.verified_clusters ?? 0}</strong></span>
      <span>Ràng buộc: <strong>${s.must_link_count ?? 0}</strong> cùng người / <strong>${s.cannot_link_count ?? 0}</strong> khác người</span>
      <span>Lần gom gần nhất: <strong>${m.duration_ms ? Math.round(m.duration_ms) + " ms" : "-"}</strong></span>
    `;
  }

  async function loadResidents() {
    const data = await api("/api/residents");
    state.residents = data.items || [];
  }

  async function loadClusters() {
    const minTrips = $("#min-trips").value;
    const filter = $("#filter-mode").value;
    const q = $("#search-input").value.trim();
    const offset = state.page * state.limit;
    const params = new URLSearchParams({
      min_trips: minTrips,
      filter,
      q,
      limit: String(state.limit),
      offset: String(offset),
    });
    const data = await api(`/api/clusters?${params}`);
    state.clusters = data.items || [];
    state.total = data.total || 0;
    renderPeopleGrid();
  }

  function renderPeopleGrid() {
    const grid = $("#people-grid");
    $("#grid-count").textContent = `Hiển thị ${state.clusters.length} / ${state.total} cụm`;

    if (!state.clusters.length) {
      grid.innerHTML = `<div class="muted">Không có cụm nào phù hợp bộ lọc.</div>`;
      $("#grid-pagination").innerHTML = "";
      return;
    }

    grid.innerHTML = state.clusters
      .map((c) => {
        const title = c.display_name || c.linked_resident_name || `Người #${c.cluster_id}`;
        const unnamed = !c.display_name && !c.linked_resident_name;
        const cls = [
          "person-card",
          c.verified ? "verified" : "",
          c.linked_resident_id ? "linked" : "",
        ]
          .filter(Boolean)
          .join(" ");
        const avatar = c.cover_url
          ? `<img loading="lazy" src="${esc(c.cover_url)}" alt="" />`
          : `<span class="avatar-empty">?</span>`;
        const tags = [];
        if (c.linked_resident_id) {
          tags.push(`<span class="pill pill-blue">Cư dân #${c.linked_resident_id}</span>`);
        } else if (c.verified) {
          tags.push(`<span class="pill pill-ok">Verified</span>`);
        }
        if (c.top_floor_out_label && c.top_floor_out_label !== "-") {
          tags.push(`<span class="pill">Tầng ${esc(c.top_floor_out_label)}</span>`);
        }
        return `
          <article class="${cls}" data-cid="${c.cluster_id}">
            <div class="avatar-wrap">${avatar}</div>
            <div class="person-name ${unnamed ? "unnamed" : ""}" title="${esc(title)}">${esc(title)}</div>
            <div class="person-sub">${c.trip_count} lượt · ${c.member_count} cụm gốc</div>
            <div class="person-tags">${tags.join("")}</div>
          </article>
        `;
      })
      .join("");

    $$(".person-card").forEach((card) => {
      card.addEventListener("click", () => openDetail(Number(card.dataset.cid)));
    });

    const totalPages = Math.max(1, Math.ceil(state.total / state.limit));
    $("#grid-pagination").innerHTML =
      totalPages <= 1
        ? ""
        : `
        <button class="btn btn-ghost" id="pg-prev" ${state.page <= 0 ? "disabled" : ""}>← Trước</button>
        <span class="muted">Trang ${state.page + 1} / ${totalPages}</span>
        <button class="btn btn-ghost" id="pg-next" ${state.page + 1 >= totalPages ? "disabled" : ""}>Sau →</button>
      `;
    const prev = $("#pg-prev");
    const next = $("#pg-next");
    if (prev) prev.onclick = () => { state.page--; loadClusters(); };
    if (next) next.onclick = () => { state.page++; loadClusters(); };
  }

  async function openDetail(clusterId) {
    const detail = await api(`/api/clusters/${clusterId}`);
    state.currentCluster = detail;
    state.selectedSplitVisitors.clear();

    const title = detail.display_name || detail.linked_resident_name || `Người #${detail.cluster_id}`;
    $("#detail-title").textContent = `${title} (Cụm #${detail.cluster_id})`;
    $("#detail-meta").textContent =
      `${detail.trip_count} lượt · ${detail.member_count} visitor gốc · cosine nội cụm TB: ${detail.avg_sim}`;
    $("#detail-cover").src = detail.cover_url || "";
    $("#f-name").value = detail.display_name || "";
    $("#f-note").value = detail.note || "";
    $("#f-verified").checked = Boolean(detail.verified);
    $("#f-hidden").checked = Boolean(detail.hidden);

    const resSelect = $("#f-resident");
    resSelect.innerHTML =
      `<option value="">— Không liên kết cư dân —</option>` +
      state.residents
        .map(
          (r) =>
            `<option value="${r.id}" ${
              Number(detail.linked_resident_id) === Number(r.id) ? "selected" : ""
            }>#${r.id} ${esc(r.name)} (F${esc(r.home_floor_label)}/${esc(r.secondary_floor_label)})</option>`
        )
        .join("");

    const topOut = (detail.floor_out_counts || []).slice(0, 3).map(([f, n]) => `T${f} (${n})`).join(", ");
    const topIn = (detail.floor_in_counts || []).slice(0, 3).map(([f, n]) => `T${f} (${n})`).join(", ");
    $("#detail-floor-hint").textContent =
      `Hay đến: ${topOut || "-"} · Hay vào: ${topIn || "-"}`;

    renderDetailPhotos(detail.photos || []);
    updatePromoteBtn();
    $("#modal-backdrop").classList.remove("hidden");
  }

  function updatePromoteBtn() {
    const btn = $("#btn-promote-resident");
    if (!btn) return;
    const rid = $("#f-resident").value;
    btn.disabled = !rid;
    const n = state.selectedSplitVisitors.size;
    btn.textContent =
      n > 0
        ? `Lưu ${n} mẫu đã chọn vào residents.db`
        : "Lưu thêm vào residents.db";
  }

  function renderDetailPhotos(photos) {
    const container = $("#detail-photos");
    const updateSplitBtn = () => {
      const n = state.selectedSplitVisitors.size;
      const btn = $("#btn-split-selected");
      btn.disabled = n === 0;
      btn.textContent = n > 0 ? `Tách ${n} visitor đã chọn (Split)` : "Tách ảnh đã chọn (Split)";
    };
    updateSplitBtn();

    if (!photos.length) {
      container.innerHTML = `<div class="muted">Không có ảnh khuôn mặt nào.</div>`;
      return;
    }

    container.innerHTML = photos
      .map((p) => {
        const img = p.image_url
          ? `<img loading="lazy" src="${esc(p.image_url)}" alt="" />`
          : `<div style="height:112px;display:flex;align-items:center;justify-content:center;color:#777">No img</div>`;
        const dimTxt = p.image_width && p.image_height ? `${p.image_width}×${p.image_height}` : "";
        const sharpTxt = p.sharpness != null ? `nét ${Math.round(p.sharpness)}` : "";
        const detTxt = p.det_score != null ? `det ${Number(p.det_score).toFixed(2)}` : "";
        const metaExtra = [dimTxt, sharpTxt, detTxt].filter(Boolean).join(" · ");
        return `
          <div class="photo-tile" data-vid="${p.visitor_id}">
            <input type="checkbox" class="photo-check" data-vid="${p.visitor_id}" />
            ${img}
            <div class="photo-cap">
              <strong>V#${p.visitor_id} · ${esc(p.floor_in_label)}→${esc(p.floor_out_label)}</strong>
              <span>${fmtTime(p.entered_at_ms)} · cos ${p.sim_to_cover}</span>
              ${metaExtra ? `<span>${esc(metaExtra)}</span>` : ""}
            </div>
          </div>
        `;
      })
      .join("");

    const syncCheckboxes = () => {
      $$("#detail-photos .photo-tile").forEach((tile) => {
        const vid = Number(tile.dataset.vid);
        const sel = state.selectedSplitVisitors.has(vid);
        tile.classList.toggle("selected", sel);
        const cb = tile.querySelector(".photo-check");
        if (cb) cb.checked = sel;
      });
      updateSplitBtn();
      updatePromoteBtn();
    };

    $$("#detail-photos .photo-tile").forEach((tile) => {
      tile.addEventListener("click", (e) => {
        const vid = Number(tile.dataset.vid);
        if (state.selectedSplitVisitors.has(vid)) {
          state.selectedSplitVisitors.delete(vid);
        } else {
          state.selectedSplitVisitors.add(vid);
        }
        syncCheckboxes();
        e.stopPropagation();
      });
    });
  }

  async function loadSuggestions() {
    const data = await api("/api/suggestions?limit=40");
    state.merges = data.merges || [];
    state.mergeCursor = 0;
    state.residentSuggestions = data.residents || [];
    $("#badge-review").textContent = state.merges.length + state.residentSuggestions.length;
    renderMergeQueue();
    renderResidentQueue();
  }

  function renderMergeQueue() {
    const host = $("#merge-queue");
    const item = state.merges[state.mergeCursor];
    if (!item) {
      host.innerHTML = `<div class="muted">Không còn cặp gợi ý gộp nào ở ngưỡng hiện tại.</div>`;
      return;
    }
    const sideHtml = (s) => {
      const imgs = (s.sample_urls || []).slice(0, 4);
      const imgTags = imgs.length
        ? imgs.map((u) => `<img src="${esc(u)}" alt="" />`).join("")
        : `<span class="muted">Không có ảnh</span>`;
      const name = s.display_name || `Người #${s.cluster_id}`;
      return `
        <div class="merge-side">
          <div class="sample-strip">${imgTags}</div>
          <div><strong>${esc(name)}</strong></div>
          <div class="muted">${s.trip_count} lượt · Tầng hay đến: ${esc(s.top_floor_out_label)}</div>
        </div>
      `;
    };

    host.innerHTML = `
      <div class="merge-card">
        <div class="merge-pair">
          ${sideHtml(item.cluster_a)}
          <div class="merge-score">
            Cosine
            <strong>${item.similarity.toFixed(3)}</strong>
            <span>(${state.mergeCursor + 1} / ${state.merges.length})</span>
          </div>
          ${sideHtml(item.cluster_b)}
        </div>
        <div class="merge-actions">
          <button class="btn btn-ok" id="btn-same">✓ Cùng 1 người [Y]</button>
          <button class="btn btn-danger" id="btn-diff">✕ Khác người [N]</button>
          <button class="btn btn-ghost" id="btn-skip">Bỏ qua [S]</button>
        </div>
      </div>
    `;

    $("#btn-same").onclick = () => handleMergeDecision("same");
    $("#btn-diff").onclick = () => handleMergeDecision("diff");
    $("#btn-skip").onclick = () => handleMergeDecision("skip");
  }

  async function handleMergeDecision(action) {
    const item = state.merges[state.mergeCursor];
    if (!item) return;
    if (action === "skip") {
      state.mergeCursor++;
      renderMergeQueue();
      return;
    }
    try {
      if (action === "same") {
        await api("/api/clusters/merge", {
          method: "POST",
          body: JSON.stringify({
            cluster_a: item.cluster_a.cluster_id,
            cluster_b: item.cluster_b.cluster_id,
          }),
        });
        toast("Đã gộp 2 cụm (lưu must_link)");
        await Promise.all([loadSummary(), loadClusters(), loadSuggestions()]);
      } else {
        await api("/api/clusters/not-same", {
          method: "POST",
          body: JSON.stringify({
            cluster_a: item.cluster_a.cluster_id,
            cluster_b: item.cluster_b.cluster_id,
          }),
        });
        toast("Đã đánh dấu khác người (lưu cannot_link)");
        state.merges.splice(state.mergeCursor, 1);
        $("#badge-review").textContent = state.merges.length + state.residentSuggestions.length;
        renderMergeQueue();
        await loadSummary();
      }
    } catch (err) {
      toast(`Lỗi: ${err.message}`);
    }
  }

  function renderResidentQueue() {
    const host = $("#resident-queue");
    if (!state.residentSuggestions.length) {
      host.innerHTML = `<div class="muted">Không có gợi ý khớp cư dân mới.</div>`;
      return;
    }
    host.innerHTML = state.residentSuggestions
      .map(
        (item, idx) => `
        <div class="res-card">
          <img src="${esc(item.cluster.cover_url || "")}" alt="" />
          <div class="res-info">
            <div><strong>Cụm #${item.cluster.cluster_id}</strong> (${item.cluster.trip_count} lượt)</div>
            <div class="muted">Giống <strong>${esc(item.resident.name)}</strong> (#${item.resident.id}, F${esc(item.resident.home_floor_label)}/${esc(item.resident.secondary_floor_label)})</div>
            <div style="margin-top:4px"><span class="pill pill-blue">max cosine ${item.similarity.toFixed(3)}</span></div>
          </div>
          <div class="res-actions">
            <button class="btn btn-ok" data-res-ok="${idx}">Đúng người</button>
            <button class="btn btn-ghost" data-res-no="${idx}">Không phải</button>
          </div>
        </div>
      `
      )
      .join("");

    $$("[data-res-ok]").forEach((b) => {
      b.onclick = async () => {
        const it = state.residentSuggestions[Number(b.dataset.resOk)];
        await api("/api/suggestions/link-resident", {
          method: "POST",
          body: JSON.stringify({ cluster_id: it.cluster.cluster_id, resident_id: it.resident.id }),
        });
        toast(`Đã gắn cụm #${it.cluster.cluster_id} với ${it.resident.name}`);
        await Promise.all([loadSummary(), loadClusters(), loadSuggestions()]);
      };
    });
    $$("[data-res-no]").forEach((b) => {
      b.onclick = async () => {
        const it = state.residentSuggestions[Number(b.dataset.resNo)];
        await api("/api/suggestions/dismiss-resident", {
          method: "POST",
          body: JSON.stringify({ cluster_id: it.cluster.cluster_id, resident_id: it.resident.id }),
        });
        toast("Đã bỏ qua gợi ý cư dân");
        await loadSuggestions();
      };
    });
  }

  async function loadResidentsDetail() {
    const data = await api("/api/residents/detail");
    const items = data.items || [];
    $("#badge-residents").textContent = items.length;
    const host = $("#residents-list");
    if (!items.length) {
      host.innerHTML = `<div class="muted">Không tìm thấy cư dân nào trong residents.db.</div>`;
      return;
    }
    host.innerHTML = items
      .map((r) => {
        const samples = r.cabin_embeddings || [];
        const samplesHtml = samples.length
          ? `<div class="cabin-samples">${samples
              .map(
                (s) => `
                <div class="cabin-sample">
                  ${
                    s.image_url
                      ? `<img loading="lazy" src="${esc(s.image_url)}" alt="" />`
                      : `<div class="cabin-sample-empty">Không ảnh</div>`
                  }
                  <div class="cabin-sample-meta">
                    <span>#${s.id} · Q ${s.quality_score != null ? s.quality_score : "-"}</span>
                    <span title="${esc(s.created_at || "")}">${esc((s.created_at || "").slice(5, 16))}</span>
                    <button class="btn btn-danger btn-xs" data-del-rid="${r.id}" data-del-eid="${s.id}">✕ Xóa</button>
                  </div>
                </div>
              `
              )
              .join("")}</div>`
          : `<div class="muted" style="font-size:12px">Chưa có mẫu góc cabin (<code>source='cabin'</code>) — hệ thống sẽ tự học khi nhận diện cực chắc chắn hoặc bạn có thể thêm tay từ modal cụm.</div>`;

        return `
          <article class="resident-card">
            <div class="resident-card-head">
              <div>
                <h3>#${r.id} ${esc(r.name)}</h3>
                <div class="muted" style="font-size:12px">
                  Tầng ${esc(r.home_floor_label)}/${esc(r.secondary_floor_label)} · ${esc(r.role || "staff")} · Khớp: ${r.match_count || 0} lần
                </div>
              </div>
              <div class="person-tags" style="margin:0">
                <span class="pill pill-blue">id_photo: ${r.id_photo_count}</span>
                <span class="pill ${r.cabin_count > 0 ? "pill-ok" : ""}">cabin: ${r.cabin_count}</span>
              </div>
            </div>
            ${samplesHtml}
          </article>
        `;
      })
      .join("");

    $$("[data-del-eid]").forEach((btn) => {
      btn.onclick = async () => {
        const rid = Number(btn.dataset.delRid);
        const eid = Number(btn.dataset.delEid);
        if (!window.confirm(`Xóa mẫu góc cabin #${eid} của cư dân #${rid} khỏi residents.db?`)) {
          return;
        }
        try {
          await api(`/api/residents/${rid}/embeddings/${eid}/delete`, {
            method: "POST",
            body: "{}",
          });
          toast(`Đã xóa mẫu cabin #${eid} (app sẽ tự nạp lại sau vài giây)`);
          await loadResidentsDetail();
        } catch (err) {
          toast(`Lỗi xóa: ${err.message}`);
        }
      };
    });
  }

  async function loadBenchmark() {
    const vOnly = $("#bench-verified-only").checked ? "1" : "0";
    const data = await api(`/api/benchmark?verified_only=${vOnly}`);
    state.lastBenchMarkdown = data.markdown || "";
    const host = $("#benchmark-content");

    if (!data.ready) {
      host.innerHTML = `
        <p><strong>Chưa đủ dữ liệu gán nhãn để tính FAR/FRR.</strong></p>
        <p class="muted">Hiện có <strong>${data.labeled_people}</strong> người đã gán nhãn (${data.labeled_embeddings} vector). Hãy đặt tên hoặc gắn cư dân cho ít nhất <strong>2 người</strong> ở tab Mọi người / Duyệt gợi ý rồi bấm <em>Tính lại FAR/FRR</em>.</p>
      `;
      return;
    }

    const rowsHtml = data.rows
      .map(
        (r) => `
        <tr class="${r.threshold === 0.35 ? "highlight" : ""}">
          <td><strong>${r.threshold.toFixed(2)}</strong>${r.threshold === 0.35 ? ' <span class="pill pill-blue">mặc định</span>' : ""}</td>
          <td>${r.far_pct.toFixed(3)}%</td>
          <td>${r.frr_pct.toFixed(3)}%</td>
          <td>${r.tar_pct.toFixed(3)}%</td>
          <td>${r.f1.toFixed(4)}</td>
          <td>${r.tp}</td>
          <td>${r.fn}</td>
          <td>${r.fp}</td>
        </tr>
      `
      )
      .join("");

    host.innerHTML = `
      <div class="muted">
        Số người đã gán nhãn: <strong>${data.labeled_people}</strong> (${data.labeled_visitors} visitor, ${data.labeled_embeddings} vector) ·
        Cặp cùng người: <strong>${data.genuine_pairs}</strong> (median cosine <code>${data.genuine_median}</code>) ·
        Cặp khác người: <strong>${data.impostor_pairs}</strong> (median <code>${data.impostor_median}</code>, P99 <code>${data.impostor_p99}</code>)
      </div>
      <table>
        <thead>
          <tr>
            <th>Ngưỡng (--match-thr)</th>
            <th>FAR (%)</th>
            <th>FRR (%)</th>
            <th>TAR (%)</th>
            <th>F1</th>
            <th>TP</th>
            <th>FN</th>
            <th>FP</th>
          </tr>
        </thead>
        <tbody>${rowsHtml}</tbody>
      </table>
    `;
  }

  // Event bindings
  $$(".tab").forEach((btn) => {
    btn.onclick = () => {
      state.tab = btn.dataset.tab;
      $$(".tab").forEach((t) => t.classList.toggle("active", t === btn));
      $$(".view").forEach((v) => v.classList.toggle("active", v.id === `view-${state.tab}`));
      if (state.tab === "review") loadSuggestions();
      if (state.tab === "residents") loadResidentsDetail();
      if (state.tab === "benchmark") loadBenchmark();
    };
  });

  $("#thr-slider").oninput = (e) => {
    $("#thr-val").textContent = Number(e.target.value).toFixed(2);
  };

  $("#btn-recluster").onclick = async () => {
    const btn = $("#btn-recluster");
    btn.disabled = true;
    btn.textContent = "Đang gom cụm...";
    try {
      const thr = Number($("#thr-slider").value);
      const minSharp = Number($("#min-sharpness").value || 0);
      const minQual = Number($("#min-quality").value || 0);
      const minDet = Number($("#min-det-score").value || 0);
      const sinceDate = $("#since-date").value || "";
      const res = await api("/api/recluster", {
        method: "POST",
        body: JSON.stringify({
          threshold: thr,
          min_sharpness: minSharp,
          min_quality: minQual,
          min_det_score: minDet,
          since_date: sinceDate,
        }),
      });
      state.page = 0;
      toast(`Xong: ${res.visitor_count} visitors → ${res.cluster_count} cụm (${res.duration_ms} ms)`);
      await Promise.all([loadSummary(), loadClusters()]);
      if (state.tab === "review") await loadSuggestions();
    } catch (err) {
      toast(`Lỗi: ${err.message}`);
    } finally {
      btn.disabled = false;
      btn.textContent = "Gom cụm lại";
    }
  };

  let searchTimer = null;
  $("#search-input").oninput = () => {
    clearTimeout(searchTimer);
    searchTimer = setTimeout(() => { state.page = 0; loadClusters(); }, 200);
  };
  $("#filter-mode").onchange = () => { state.page = 0; loadClusters(); };
  $("#min-trips").onchange = () => { state.page = 0; loadClusters(); };

  $("#modal-close").onclick = () => $("#modal-backdrop").classList.add("hidden");
  $("#modal-backdrop").onclick = (e) => {
    if (e.target.id === "modal-backdrop") $("#modal-backdrop").classList.add("hidden");
  };

  $("#label-form").onsubmit = async (e) => {
    e.preventDefault();
    if (!state.currentCluster) return;
    try {
      const rawRes = $("#f-resident").value;
      await api(`/api/clusters/${state.currentCluster.cluster_id}/label`, {
        method: "POST",
        body: JSON.stringify({
          display_name: $("#f-name").value,
          note: $("#f-note").value,
          linked_resident_id: rawRes ? Number(rawRes) : null,
          verified: $("#f-verified").checked,
          hidden: $("#f-hidden").checked,
        }),
      });
      toast("Đã lưu nhãn vào DB POC");
      $("#modal-backdrop").classList.add("hidden");
      await Promise.all([loadSummary(), loadClusters()]);
    } catch (err) {
      toast(`Lỗi: ${err.message}`);
    }
  };

  $("#btn-split-selected").onclick = async () => {
    if (!state.currentCluster || state.selectedSplitVisitors.size === 0) return;
    try {
      await api(`/api/clusters/${state.currentCluster.cluster_id}/split`, {
        method: "POST",
        body: JSON.stringify({ visitor_ids: Array.from(state.selectedSplitVisitors) }),
      });
      toast("Đã tách cụm và lưu ràng buộc cannot_link");
      $("#modal-backdrop").classList.add("hidden");
      await Promise.all([loadSummary(), loadClusters()]);
    } catch (err) {
      toast(`Lỗi: ${err.message}`);
    }
  };

  $("#f-resident").onchange = updatePromoteBtn;

  $("#btn-promote-resident").onclick = async () => {
    if (!state.currentCluster) return;
    const rawRes = $("#f-resident").value;
    if (!rawRes) return;
    const rid = Number(rawRes);
    const resObj = state.residents.find((r) => Number(r.id) === rid);
    const resName = resObj ? resObj.name : `#${rid}`;
    const selectedVids = Array.from(state.selectedSplitVisitors);
    const desc =
      selectedVids.length > 0
        ? `${selectedVids.length} mẫu bạn đã tick chọn`
        : "tối đa 3 mẫu nét và đa dạng nhất trong cụm";
    if (
      !window.confirm(
        `Lưu thêm ${desc} vào hồ sơ cư dân "${resName}" (#${rid}) trong residents.db (source='cabin')?\n` +
          `App nhận diện sẽ tự động nạp lại sau vài giây.`
      )
    ) {
      return;
    }
    const btn = $("#btn-promote-resident");
    btn.disabled = true;
    try {
      const res = await api(`/api/clusters/${state.currentCluster.cluster_id}/promote-to-resident`, {
        method: "POST",
        body: JSON.stringify({
          resident_id: rid,
          visitor_ids: selectedVids,
          max_add: selectedVids.length > 0 ? Math.min(10, selectedVids.length) : 3,
        }),
      });
      toast(
        `Đã lưu ${res.added} mẫu góc cabin vào residents.db ` +
          `(bỏ qua trùng: ${res.skipped_duplicate}, tổng cabin: ${res.total_cabin})`
      );
      if (state.tab === "residents") await loadResidentsDetail();
    } catch (err) {
      toast(`Lỗi lưu mẫu: ${err.message}`);
    } finally {
      updatePromoteBtn();
    }
  };

  $("#btn-reload-residents").onclick = loadResidentsDetail;
  $("#btn-reload-suggestions").onclick = loadSuggestions;
  $("#btn-run-bench").onclick = loadBenchmark;
  $("#bench-verified-only").onchange = loadBenchmark;
  $("#btn-copy-md").onclick = async () => {
    if (!state.lastBenchMarkdown) await loadBenchmark();
    try {
      await navigator.clipboard.writeText(state.lastBenchMarkdown);
      toast("Đã copy bảng Markdown");
    } catch (_) {
      toast("Không copy tự động được — dùng nút Tải CSV");
    }
  };
  $("#btn-dl-csv").onclick = () => {
    const vOnly = $("#bench-verified-only").checked ? "1" : "0";
    window.location.href = `/api/benchmark/export?format=csv&verified_only=${vOnly}`;
  };

  document.addEventListener("keydown", (e) => {
    if (state.tab !== "review") return;
    if (!$("#modal-backdrop").classList.contains("hidden")) return;
    if (["INPUT", "TEXTAREA", "SELECT"].includes(document.activeElement?.tagName)) return;
    const k = e.key.toLowerCase();
    if (k === "y") handleMergeDecision("same");
    else if (k === "n") handleMergeDecision("diff");
    else if (k === "s") handleMergeDecision("skip");
  });

  // Boot
  (async () => {
    try {
      await Promise.all([loadResidents(), loadSummary()]);
      await Promise.all([loadClusters(), loadSuggestions()]);
    } catch (err) {
      toast(`Lỗi khởi tạo: ${err.message}`);
    }
  })();
})();
