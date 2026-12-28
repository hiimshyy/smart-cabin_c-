(() => {
  const state = {
    tab: "people",
    page: 0,
    limit: 80,
    clusters: [],
    allClusterOptions: [],
    moveHighlightIdx: -1,
    galHighlightIdx: -1,
    total: 0,
    residents: [],
    residentsDetailItems: [],
    expandedResidentIds: new Set(),
    merges: [],
    mergeCursor: 0,
    residentSuggestions: [],
    currentCluster: null,
    selectedSplitVisitors: new Set(),
    selectedTripKeys: new Set(),
    photos: [],
    photoPage: 0,
    photoLimit: 120,
    photoTotal: 0,
    selectedGalleryKeys: new Set(),
    imgVer: 0,
    crop: null,
    lastBenchMarkdown: "",
  };

  const $ = (sel) => document.querySelector(sel);
  const $$ = (sel) => Array.from(document.querySelectorAll(sel));

  function imgSrc(url) {
    if (!url) return "";
    if (!state.imgVer) return url;
    return url + (url.includes("?") ? "&" : "?") + "v=" + state.imgVer;
  }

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
    const trCnt = s.trashed_photos_count ?? 0;
    $("#badge-trash").textContent = trCnt > 0 ? `🗑 ${trCnt}` : "0";
    $("#summary-bar").innerHTML = `
      <span>Cư dân (residents.db): <strong>${s.residents_count ?? 0}</strong></span>
      <span>Visitors gốc: <strong>${m.visitor_count ?? 0}</strong></span>
      <span>Sau gom cụm: <strong>${m.cluster_count ?? 0}</strong> (≥2 lượt: <strong>${s.multi_trip_clusters ?? 0}</strong>)</span>
      <span>Cư dân: <strong>${s.resident_clusters ?? 0}</strong> · Đã đặt tên / xác nhận: <strong>${s.labeled_clusters ?? 0}</strong> · Chưa phân loại: <strong>${s.unnamed_clusters ?? 0}</strong></span>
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
          ? `<img loading="lazy" src="${esc(imgSrc(c.cover_url))}" alt="" onerror="this.replaceWith(Object.assign(document.createElement('span'),{className:'avatar-empty',textContent:'?'}))" />`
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

  function normSearch(s) {
    return String(s || "")
      .normalize("NFD")
      .replace(/[\u0300-\u036f]/g, "")
      .replace(/đ/g, "d")
      .replace(/Đ/g, "d")
      .toLowerCase()
      .trim();
  }

  function updateMoveActionBtn() {
    const moveBtn = $("#btn-move-selected");
    const nt = state.selectedTripKeys.size;
    moveBtn.disabled = !$("#move-target-cluster").value;
    moveBtn.textContent =
      nt > 0 ? `Chuyển ${nt} ảnh sang cụm đích` : "Gộp cả cụm này sang cụm đích";
  }

  function setMoveTarget(opt) {
    const hidden = $("#move-target-cluster");
    const input = $("#move-target-search");
    const clearBtn = $("#move-target-clear");
    if (!opt) {
      hidden.value = "";
      input.value = "";
      clearBtn.classList.add("hidden");
    } else {
      const lbl = opt.display_name || opt.linked_resident_name || `Người #${opt.cluster_id}`;
      hidden.value = String(opt.cluster_id);
      input.value = `#${opt.cluster_id} ${lbl} (${opt.trip_count} lượt)`;
      clearBtn.classList.remove("hidden");
    }
    $("#move-target-dropdown").classList.add("hidden");
    state.moveHighlightIdx = -1;
    updateMoveActionBtn();
  }

  function filterMoveOptions(queryText) {
    const curCid = Number(state.currentCluster?.cluster_id || 0);
    const raw = normSearch(queryText);
    const digitsOnly = raw.replace(/^#/, "");
    const list = state.allClusterOptions.filter((c) => Number(c.cluster_id) !== curCid);
    if (!raw) return list;
    return list.filter((c) => {
      const idStr = String(c.cluster_id);
      if (digitsOnly && /^\d+$/.test(digitsOnly)) {
        if (idStr === digitsOnly || idStr.startsWith(digitsOnly)) return true;
      }
      const lbl = normSearch(c.display_name || c.linked_resident_name || `nguoi #${idStr}`);
      return lbl.includes(raw) || `#${idStr}`.includes(raw) || idStr.includes(raw);
    });
  }

  function renderMoveDropdown(queryText) {
    const dd = $("#move-target-dropdown");
    const matches = filterMoveOptions(queryText);
    const MAX_SHOW = 150;
    const shown = matches.slice(0, MAX_SHOW);
    if (!shown.length) {
      dd.innerHTML = `<div class="move-picker-empty">Không tìm thấy cụm nào phù hợp</div>`;
      dd.classList.remove("hidden");
      return;
    }
    const itemsHtml = shown
      .map((c, idx) => {
        const lbl = c.display_name || c.linked_resident_name || `Người #${c.cluster_id}`;
        const vMark = c.verified ? " ✓" : "";
        const hidMark = c.hidden ? " [ẩn]" : "";
        const thumb = c.cover_url
          ? `<img loading="lazy" src="${esc(imgSrc(c.cover_url))}" alt="" onerror="this.replaceWith(Object.assign(document.createElement('span'),{className:'mp-noimg',textContent:'#'}))" />`
          : `<span class="mp-noimg">#</span>`;
        const cls = idx === state.moveHighlightIdx ? "move-picker-item active" : "move-picker-item";
        return `
          <div class="${cls}" role="option" data-mp-cid="${c.cluster_id}">
            ${thumb}
            <span class="mp-label"><strong>#${c.cluster_id}</strong> ${esc(lbl)}${vMark}${hidMark}</span>
            <span class="mp-meta">${c.trip_count} lượt</span>
          </div>
        `;
      })
      .join("");
    const footHtml =
      matches.length > MAX_SHOW
        ? `<div class="move-picker-empty">Hiển thị ${MAX_SHOW} / ${matches.length} cụm — gõ tên hoặc #ID để lọc nhanh</div>`
        : "";
    dd.innerHTML = itemsHtml + footHtml;
    dd.classList.remove("hidden");

    dd.querySelectorAll("[data-mp-cid]").forEach((el) => {
      el.addEventListener("mousedown", (e) => {
        e.preventDefault();
        const cid = Number(el.dataset.mpCid);
        const found = state.allClusterOptions.find((x) => Number(x.cluster_id) === cid);
        if (found) setMoveTarget(found);
      });
    });
  }

  async function loadAllClusterOptions() {
    const data = await api("/api/clusters/options");
    state.allClusterOptions = data.items || [];
    const totalAll = state.allClusterOptions.length;
    const totalOthers = Math.max(0, totalAll - 1);
    const moveIn = $("#move-target-search");
    if (moveIn) moveIn.placeholder = `Tìm cụm đích trong ${totalOthers} cụm (tên, #ID)...`;
    const galIn = $("#gal-target-search");
    if (galIn) galIn.placeholder = `Tìm cụm đích trong ${totalAll} cụm (tên, #ID)...`;
  }

  async function openDetail(clusterId) {
    const [detail] = await Promise.all([
      api(`/api/clusters/${clusterId}`),
      loadAllClusterOptions(),
    ]);
    state.currentCluster = detail;
    state.selectedSplitVisitors.clear();
    state.selectedTripKeys.clear();

    const title = detail.display_name || detail.linked_resident_name || `Người #${detail.cluster_id}`;
    $("#detail-title").textContent = `${title} (Cụm #${detail.cluster_id})`;
    $("#detail-meta").textContent =
      `${detail.trip_count} lượt · ${detail.member_count} visitor gốc · cosine nội cụm TB: ${detail.avg_sim}`;
    const detailCoverEl = $("#detail-cover");
    if (detail.cover_url) {
      detailCoverEl.style.visibility = "";
      detailCoverEl.src = imgSrc(detail.cover_url);
      detailCoverEl.onerror = () => {
        detailCoverEl.style.visibility = "hidden";
      };
    } else {
      detailCoverEl.removeAttribute("src");
      detailCoverEl.style.visibility = "hidden";
    }
    const resSelect = $("#f-resident");
    resSelect.innerHTML =
      `<option value="">— Không liên kết cư dân —</option>` +
      state.residents
        .map(
          (r) =>
            `<option value="${r.id}" ${
              Number(detail.linked_resident_id) === Number(r.id) ? "selected" : ""
            }>#${r.id} ${esc(r.name)}${r.ext_id ? ` [${esc(r.ext_id)}]` : ""} (F${esc(r.home_floor_label)}/${esc(r.secondary_floor_label)})</option>`
        )
        .join("");

    applyResidentFormFields(detail);
    $("#f-note").value = detail.note || "";
    $("#f-verified").checked = Boolean(detail.verified);
    $("#f-hidden").checked = Boolean(detail.hidden);

    // Reset searchable all-cluster Move/Merge picker.
    setMoveTarget(null);

    const topOut = (detail.floor_out_counts || []).slice(0, 3).map(([f, n]) => `T${f} (${n})`).join(", ");
    const topIn = (detail.floor_in_counts || []).slice(0, 3).map(([f, n]) => `T${f} (${n})`).join(", ");
    $("#detail-floor-hint").textContent =
      `Hay đến: ${topOut || "-"} · Hay vào: ${topIn || "-"}`;

    renderDetailPhotos(detail.photos || []);
    updatePromoteBtn();
    updateSyncFaceCoreBtn();
    $("#modal-backdrop").classList.remove("hidden");
  }

  const ROLE_DISPLAY_MAP = {
    chairman: "Chairman",
    vice_president: "Vice President",
    deputy_general_director: "Deputy General Director",
    head: "Head",
    director: "Director",
    manager: "Manager",
    specialist: "Specialist",
    team_leader: "Team Leader",
    sales: "Sales",
    engineer: "Engineer",
    staff: "Staff",
    intern: "Intern",
    vip: "VIP",
    guest_regular: "Guest Regular",
  };

  function toDisplayRole(raw) {
    const key = String(raw || "").trim().toLowerCase().replace(/\s+/g, "_");
    return ROLE_DISPLAY_MAP[key] || "Staff";
  }

  function setSelectFloor(el, floorLabel) {
    const clean = !floorLabel || floorLabel === "-" ? "" : String(floorLabel).trim();
    if (clean && !Array.from(el.options).some((o) => o.value === clean)) {
      const opt = document.createElement("option");
      opt.value = clean;
      opt.textContent = clean;
      el.appendChild(opt);
    }
    el.value = clean;
  }

  function applyResidentFormFields(detail, overrideResidentId = undefined) {
    const rid =
      overrideResidentId !== undefined
        ? overrideResidentId
        : detail.linked_resident_id
        ? Number(detail.linked_resident_id)
        : null;
    const resObj = rid ? state.residents.find((r) => Number(r.id) === Number(rid)) : null;

    if (resObj) {
      $("#f-name").value = resObj.name || detail.display_name || "";
      $("#f-resident-code").value = resObj.ext_id || detail.resident_id_code || "";
      $("#f-role").value = toDisplayRole(resObj.role || detail.role || "Staff");
      setSelectFloor(
        $("#f-priority-floor"),
        resObj.home_floor_label && resObj.home_floor_label !== "-"
          ? resObj.home_floor_label
          : detail.priority_floor || ""
      );
      setSelectFloor(
        $("#f-secondary-floor"),
        resObj.secondary_floor_label && resObj.secondary_floor_label !== "-"
          ? resObj.secondary_floor_label
          : detail.secondary_floor || ""
      );
    } else if (overrideResidentId === undefined) {
      $("#f-name").value = detail.display_name || "";
      $("#f-resident-code").value = detail.resident_id_code || "";
      $("#f-role").value = toDisplayRole(detail.role || "Staff");
      setSelectFloor($("#f-priority-floor"), detail.priority_floor || "");
      setSelectFloor($("#f-secondary-floor"), detail.secondary_floor || "");
    }
  }

  function updateSyncFaceCoreBtn() {
    const btn = $("#btn-sync-face-core");
    if (!btn) return;
    const isLinked = Boolean($("#f-resident").value);
    const nt = state.selectedTripKeys.size;
    if (isLinked) {
      btn.textContent =
        nt > 0
          ? `Cập nhật trang chính (+${nt} ảnh)`
          : "Cập nhật lên trang chính";
    } else {
      btn.textContent =
        nt > 0
          ? `Đăng ký trang chính (${nt} ảnh)`
          : "Đăng ký lên trang chính";
    }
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

  function friendlyApiError(msg) {
    if (msg === "split_must_leave_at_least_one_photo" || msg === "split_must_leave_at_least_one_member") {
      return "Phải chừa lại ít nhất 1 ảnh trong cụm cũ";
    }
    if (msg === "no_embedding_for_new_cluster") {
      return "Ảnh unidentified chưa có vector nhận diện nên chỉ có thể gán vào cụm có sẵn";
    }
    if (msg === "name_required") return "Thiếu Name (họ tên cư dân)";
    if (msg === "invalid_resident_id") return "Resident ID chỉ được chứa chữ, số, '-' hoặc '_'";
    if (msg === "invalid_priority_floor") return "Vui lòng chọn Priority floor hợp lệ";
    if (msg === "invalid_secondary_floor") return "Secondary floor không hợp lệ";
    if (msg === "secondary_floor_same_as_priority") return "Secondary floor phải khác Priority floor";
    if (msg === "image_required_for_new_resident") {
      return "Cần ít nhất 1 ảnh còn trên đĩa (hoặc chọn ảnh) để đăng ký cư dân mới";
    }
    if (String(msg || "").startsWith("face_core_unreachable:")) {
      return "Không kết nối được dịch vụ trang đăng ký chính (face_core :3010)";
    }
    return msg;
  }

  function renderDetailPhotos(photos) {
    const container = $("#detail-photos");
    const totalPhotos = photos.length;
    const updateActionBtns = () => {
      const nt = state.selectedTripKeys.size;
      const splitBtn = $("#btn-split-selected");
      splitBtn.disabled = nt === 0 || nt >= totalPhotos;
      splitBtn.textContent = nt > 0 ? `Tách ${nt} ảnh đã chọn (Split)` : "Tách ảnh đã chọn (Split)";
      const trashBtn = $("#btn-detail-trash-selected");
      trashBtn.disabled = nt === 0;
      updateSyncFaceCoreBtn();
      trashBtn.textContent =
        nt > 0 ? `🗑 Xóa ${nt} ảnh đã chọn (Thùng rác)` : "🗑 Xóa ảnh đã chọn (Thùng rác)";
      const moveBtn = $("#btn-move-selected");
      const hasTarget = Boolean($("#move-target-cluster").value);
      moveBtn.disabled = !hasTarget;
      moveBtn.textContent =
        nt > 0 ? `Chuyển ${nt} ảnh sang cụm đích` : "Gộp cả cụm này sang cụm đích";
    };
    updateActionBtns();

    if (!photos.length) {
      container.innerHTML = `<div class="muted">Không có ảnh khuôn mặt nào.</div>`;
      return;
    }

    container.innerHTML = photos
      .map((p) => {
        const img = p.image_url
          ? `<img loading="lazy" src="${esc(imgSrc(p.image_url))}" alt="" />`
          : `<div style="height:112px;display:flex;align-items:center;justify-content:center;color:#777">No img</div>`;
        const dimTxt = p.image_width && p.image_height ? `${p.image_width}×${p.image_height}` : "";
        const sharpTxt = p.sharpness != null ? `nét ${Math.round(p.sharpness)}` : "";
        const detTxt = p.det_score != null ? `det ${Number(p.det_score).toFixed(2)}` : "";
        const metaExtra = [dimTxt, sharpTxt, detTxt].filter(Boolean).join(" · ");
        const tk = p.trip_key || "";
        const coverBtn = tk && p.image_url
          ? p.is_cover
            ? `<span class="pill pill-ok" style="font-size:10px;padding:1px 5px">★ Cover</span>`
            : `<button type="button" class="btn btn-ghost btn-xs" data-act-cover="${esc(tk)}">★ Cover</button>`
          : "";
        const cropBtn = tk && p.image_url
          ? `<button type="button" class="btn btn-ghost btn-xs" data-act-crop="${esc(tk)}" data-act-url="${esc(p.image_url)}">✂ Cắt</button>`
          : "";
        const splitBtn = tk && totalPhotos > 1
          ? `<button type="button" class="btn btn-ghost btn-xs" data-act-split="${esc(tk)}" title="Tách riêng ảnh này khỏi cụm">↗ Tách</button>`
          : "";
        const delBtn = tk
          ? `<button type="button" class="btn btn-danger btn-xs" data-act-trash="${esc(tk)}" title="Chuyển vào Thùng rác">🗑</button>`
          : "";
        const vidAttr = p.visitor_id != null ? String(p.visitor_id) : "";
        const headLine = p.is_resident_trip
          ? `<strong><span class="pill pill-ok" style="font-size:10px;padding:1px 5px">Tự nhận diện${p.identity_sim != null ? " · " + p.identity_sim : ""}</span> ${esc(p.floor_in_label)}→${esc(p.floor_out_label)}</strong>`
          : `<strong>V#${p.visitor_id} · ${esc(p.floor_in_label)}→${esc(p.floor_out_label)}</strong>`;
        const subLine = p.is_resident_trip
          ? `<span>${fmtTime(p.entered_at_ms)}</span>`
          : `<span>${fmtTime(p.entered_at_ms)} · cos ${p.sim_to_cover}</span>`;
        return `
          <div class="photo-tile" data-vid="${esc(vidAttr)}" data-tk="${esc(tk)}">
            <input type="checkbox" class="photo-check" data-vid="${esc(vidAttr)}" data-tk="${esc(tk)}" />
            ${img}
            <div class="photo-cap">
              ${headLine}
              ${subLine}
              ${metaExtra ? `<span>${esc(metaExtra)}</span>` : ""}
              <div class="tile-actions">${coverBtn}${cropBtn}${splitBtn}${delBtn}</div>
            </div>
          </div>
        `;
      })
      .join("");

    const syncCheckboxes = () => {
      state.selectedSplitVisitors.clear();
      $$("#detail-photos .photo-tile").forEach((tile) => {
        const tk = tile.dataset.tk;
        const hasVid = tile.dataset.vid !== "";
        const vid = hasVid ? Number(tile.dataset.vid) : null;
        const sel = tk
          ? state.selectedTripKeys.has(tk)
          : (vid !== null && state.selectedSplitVisitors.has(vid));
        if (sel && vid !== null && vid > 0) state.selectedSplitVisitors.add(vid);
        tile.classList.toggle("selected", sel);
        const cb = tile.querySelector(".photo-check");
        if (cb) cb.checked = sel;
      });
      updateActionBtns();
      updatePromoteBtn();
    };

    $$("#detail-photos .photo-tile").forEach((tile) => {
      tile.addEventListener("click", (e) => {
        if (e.target.closest("button")) return;
        const tk = tile.dataset.tk;
        const hasVid = tile.dataset.vid !== "";
        const vid = hasVid ? Number(tile.dataset.vid) : null;
        if (tk) {
          if (state.selectedTripKeys.has(tk)) state.selectedTripKeys.delete(tk);
          else state.selectedTripKeys.add(tk);
        } else if (vid !== null && vid > 0) {
          if (state.selectedSplitVisitors.has(vid)) state.selectedSplitVisitors.delete(vid);
          else state.selectedSplitVisitors.add(vid);
        }
        syncCheckboxes();
        e.stopPropagation();
      });
    });

    $$("#detail-photos [data-act-cover]").forEach((btn) => {
      btn.onclick = async (e) => {
        e.stopPropagation();
        if (!state.currentCluster) return;
        try {
          await api(`/api/clusters/${state.currentCluster.cluster_id}/set-cover`, {
            method: "POST",
            body: JSON.stringify({ trip_key: btn.dataset.actCover }),
          });
          toast("Đã đặt làm ảnh đại diện (Cover)");
          await Promise.all([openDetail(state.currentCluster.cluster_id), loadClusters()]);
        } catch (err) {
          toast(`Lỗi đặt Cover: ${friendlyApiError(err.message)}`);
        }
      };
    });

    $$("#detail-photos [data-act-crop]").forEach((btn) => {
      btn.onclick = (e) => {
        e.stopPropagation();
        openCropModal(btn.dataset.actCrop, btn.dataset.actUrl, `Cụm #${state.currentCluster?.cluster_id}`);
      };
    });

    $$("#detail-photos [data-act-split]").forEach((btn) => {
      btn.onclick = async (e) => {
        e.stopPropagation();
        await splitTripKeys([btn.dataset.actSplit]);
      };
    });

    $$("#detail-photos [data-act-trash]").forEach((btn) => {
      btn.onclick = async (e) => {
        e.stopPropagation();
        await trashTripKeys([btn.dataset.actTrash], true);
      };
    });
  }

  async function reloadDetailKeepScroll(clusterId) {
    const bodyEl = $(".modal-body");
    const prevScroll = bodyEl ? bodyEl.scrollTop : 0;
    await openDetail(clusterId);
    if (bodyEl) bodyEl.scrollTop = prevScroll;
  }

  async function splitTripKeys(tripKeys) {
    if (!state.currentCluster || !tripKeys || !tripKeys.length) return;
    const cid = state.currentCluster.cluster_id;
    try {
      const res = await api(`/api/clusters/${cid}/split`, {
        method: "POST",
        body: JSON.stringify({ trip_keys: tripKeys }),
      });
      const parts = [];
      if (res.new_cluster_id) parts.push(`tạo cụm mới #${res.new_cluster_id}`);
      if (res.unidentified_trips > 0) {
        parts.push(`${res.unidentified_trips} ảnh cũ gỡ sang unidentified`);
      }
      toast(`Đã tách ${tripKeys.length} ảnh (${parts.join(", ") || "đã lưu cannot_link"})`);
      await Promise.all([loadSummary(), loadClusters()]);
      if (res.stay_cluster_id) {
        await reloadDetailKeepScroll(res.stay_cluster_id);
      } else {
        $("#modal-backdrop").classList.add("hidden");
      }
    } catch (err) {
      toast(`Lỗi tách ảnh: ${friendlyApiError(err.message)}`);
    }
  }

  async function trashTripKeys(tripKeys, fromDetailModal = false) {
    if (!tripKeys || !tripKeys.length) return;
    try {
      const payload = { trip_keys: tripKeys };
      if (fromDetailModal && state.currentCluster) {
        payload.source_cluster_id = state.currentCluster.cluster_id;
      }
      const res = await api("/api/photos/trash", {
        method: "POST",
        body: JSON.stringify(payload),
      });
      toast(`Đã chuyển ${res.trashed} ảnh vào Thùng rác (có thể Khôi phục)`);
      await Promise.all([loadSummary(), loadClusters()]);
      if (state.tab === "photos") await loadPhotos(true);
      if (fromDetailModal && state.currentCluster) {
        if (res.stay_cluster_id) {
          await reloadDetailKeepScroll(res.stay_cluster_id);
        } else {
          $("#modal-backdrop").classList.add("hidden");
        }
      }
    } catch (err) {
      toast(`Lỗi xóa ảnh: ${friendlyApiError(err.message)}`);
    }
  }

  // ---- TAB: PHOTO GALLERY & TRASH -----------------------------------------

  function updateGalClusterBtns() {
    const n = state.selectedGalleryKeys.size;
    const hasTarget = Boolean($("#gal-target-cluster").value);
    const bar = $("#gallery-cluster-bar");
    const btnAssign = $("#btn-gal-assign");
    const btnCreate = $("#btn-gal-create");
    const selCount = $("#gal-sel-count");
    const btnClear = $("#btn-gal-clear-sel");
    const btnTrash = $("#btn-gal-trash-sel");
    if (bar) bar.classList.toggle("has-selection", n > 0);
    if (btnAssign) {
      btnAssign.disabled = n === 0 || !hasTarget;
      btnAssign.textContent = n > 0 ? `→ Gán ${n} ảnh vào cụm đích` : "→ Gán vào cụm đích";
    }
    if (btnCreate) {
      btnCreate.disabled = n === 0;
      btnCreate.textContent = n > 0 ? `+ Tạo cụm mới (${n} ảnh)` : "+ Tạo cụm mới";
    }
    if (selCount) {
      selCount.classList.toggle("hidden", n === 0);
      selCount.textContent = `Đã chọn ${n}`;
    }
    if (btnClear) {
      btnClear.classList.toggle("hidden", n === 0);
    }
    if (btnTrash) {
      btnTrash.classList.toggle("hidden", n === 0);
      btnTrash.disabled = n === 0;
      btnTrash.textContent = n > 0 ? `🗑 Xóa (${n})` : "🗑 Xóa";
    }
  }

  function setGalTarget(opt) {
    const hidden = $("#gal-target-cluster");
    const input = $("#gal-target-search");
    const clearBtn = $("#gal-target-clear");
    if (!opt) {
      hidden.value = "";
      input.value = "";
      clearBtn.classList.add("hidden");
    } else {
      const lbl = opt.display_name || opt.linked_resident_name || `Người #${opt.cluster_id}`;
      hidden.value = String(opt.cluster_id);
      input.value = `#${opt.cluster_id} ${lbl} (${opt.trip_count} lượt)`;
      clearBtn.classList.remove("hidden");
    }
    $("#gal-target-dropdown").classList.add("hidden");
    state.galHighlightIdx = -1;
    updateGalClusterBtns();
  }

  function filterGalOptions(queryText) {
    const raw = normSearch(queryText);
    const digitsOnly = raw.replace(/^#/, "");
    const list = state.allClusterOptions;
    if (!raw) return list;
    return list.filter((c) => {
      const idStr = String(c.cluster_id);
      if (digitsOnly && /^\d+$/.test(digitsOnly)) {
        if (idStr === digitsOnly || idStr.startsWith(digitsOnly)) return true;
      }
      const lbl = normSearch(c.display_name || c.linked_resident_name || `nguoi #${idStr}`);
      return lbl.includes(raw) || `#${idStr}`.includes(raw) || idStr.includes(raw);
    });
  }

  function renderGalDropdown(queryText) {
    const dd = $("#gal-target-dropdown");
    const matches = filterGalOptions(queryText);
    const MAX_SHOW = 150;
    const shown = matches.slice(0, MAX_SHOW);
    if (!shown.length) {
      dd.innerHTML = `<div class="move-picker-empty">Không tìm thấy cụm nào phù hợp</div>`;
      dd.classList.remove("hidden");
      return;
    }
    const itemsHtml = shown
      .map((c, idx) => {
        const lbl = c.display_name || c.linked_resident_name || `Người #${c.cluster_id}`;
        const vMark = c.verified ? " ✓" : "";
        const hidMark = c.hidden ? " [ẩn]" : "";
        const thumb = c.cover_url
          ? `<img loading="lazy" src="${esc(imgSrc(c.cover_url))}" alt="" onerror="this.replaceWith(Object.assign(document.createElement('span'),{className:'mp-noimg',textContent:'#'}))" />`
          : `<span class="mp-noimg">#</span>`;
        const cls = idx === state.galHighlightIdx ? "move-picker-item active" : "move-picker-item";
        return `
          <div class="${cls}" role="option" data-gp-cid="${c.cluster_id}">
            ${thumb}
            <span class="mp-label"><strong>#${c.cluster_id}</strong> ${esc(lbl)}${vMark}${hidMark}</span>
            <span class="mp-meta">${c.trip_count} lượt</span>
          </div>
        `;
      })
      .join("");
    const footHtml =
      matches.length > MAX_SHOW
        ? `<div class="move-picker-empty">Hiển thị ${MAX_SHOW} / ${matches.length} cụm — gõ tên hoặc #ID để lọc nhanh</div>`
        : "";
    dd.innerHTML = itemsHtml + footHtml;
    dd.classList.remove("hidden");

    dd.querySelectorAll("[data-gp-cid]").forEach((el) => {
      el.addEventListener("mousedown", (e) => {
        e.preventDefault();
        const cid = Number(el.dataset.gpCid);
        const found = state.allClusterOptions.find((x) => Number(x.cluster_id) === cid);
        if (found) setGalTarget(found);
      });
    });
  }

  async function loadPhotos(keepScroll = false) {
    const prevScrollY = keepScroll ? window.scrollY : null;
    const kindVal = $("#photo-kind").value;
    const isTrash = kindVal === "trash";
    const ext = $("#photo-ext").value;
    const minDet = $("#photo-min-det").value;
    const sinceDate = $("#photo-since-date").value || "";
    const offset = state.photoPage * state.photoLimit;
    const params = new URLSearchParams({
      kind: isTrash ? "all" : kindVal,
      ext,
      min_det_score: minDet,
      since_date: sinceDate,
      trashed: isTrash ? "1" : "0",
      limit: String(state.photoLimit),
      offset: String(offset),
    });
    const [data] = await Promise.all([
      api(`/api/photos?${params}`),
      loadAllClusterOptions(),
    ]);
    state.photos = data.items || [];
    state.photoTotal = data.total || 0;
    state.selectedGalleryKeys.clear();
    const trCnt = data.trashed_total ?? 0;
    $("#badge-trash").textContent = trCnt > 0 ? `🗑 ${trCnt}` : "0";
    renderPhotoGallery(isTrash, trCnt);
    if (prevScrollY !== null) {
      requestAnimationFrame(() => window.scrollTo(0, prevScrollY));
    }
  }

  function renderPhotoGallery(isTrash, trashedTotal) {
    const host = $("#photo-gallery");
    $("#photo-count").textContent = `Hiển thị ${state.photos.length} / ${state.photoTotal} ảnh`;

    const clusterBar = $("#gallery-cluster-bar");
    if (clusterBar) clusterBar.classList.toggle("hidden", isTrash);

    const btnTrash = $("#btn-photo-trash-sel");
    const btnRestore = $("#btn-photo-restore-sel");
    const btnEmpty = $("#btn-photo-empty-trash");
    btnTrash.classList.toggle("hidden", isTrash);
    btnRestore.classList.toggle("hidden", !isTrash);
    btnEmpty.classList.toggle("hidden", !isTrash);
    btnEmpty.disabled = trashedTotal === 0;
    btnEmpty.textContent = `🔥 Dọn thùng rác (${trashedTotal} ảnh)`;

    const updateSelBtns = () => {
      const n = state.selectedGalleryKeys.size;
      btnTrash.disabled = n === 0;
      btnTrash.textContent = n > 0 ? `🗑 Xóa ${n} ảnh vào Thùng rác` : "🗑 Xóa vào Thùng rác";
      btnRestore.disabled = n === 0;
      btnRestore.textContent = n > 0 ? `↩ Khôi phục ${n} ảnh` : "↩ Khôi phục đã chọn";
      updateGalClusterBtns();
    };
    updateSelBtns();

    if (!state.photos.length) {
      host.innerHTML = `<div class="muted">${
        isTrash ? "Thùng rác đang trống." : "Không có ảnh nào phù hợp bộ lọc."
      }</div>`;
      $("#photo-pagination").innerHTML = "";
      return;
    }

    host.innerHTML = state.photos
      .map((p) => {
        const extCls = p.ext === "png" ? "png" : "";
        let kindTag = "";
        if (p.identity_kind === "resident") {
          const cLbl = p.cluster_name ? ` · ${esc(p.cluster_name)}` : "";
          const vMark = p.cluster_verified ? " ✓" : "";
          const cBtn = p.cluster_id
            ? `<button type="button" class="pill pill-blue pill-link" data-gal-open-cid="${p.cluster_id}" title="Mở chi tiết cụm #${p.cluster_id}">C#${p.cluster_id}${cLbl}${vMark}</button>`
            : "";
          kindTag = `${cBtn}<span class="pill pill-ok">Cư dân #${p.resident_id ?? "?"}</span>`;
        } else if (p.cluster_id) {
          const cLbl = p.cluster_name ? ` · ${esc(p.cluster_name)}` : "";
          const vMark = p.cluster_verified ? " ✓" : "";
          const resPill =
            p.linked_resident_id != null
              ? `<span class="pill pill-ok">Cư dân #${p.linked_resident_id}</span>`
              : "";
          kindTag =
            `<button type="button" class="pill pill-blue pill-link" data-gal-open-cid="${p.cluster_id}" title="Mở chi tiết cụm #${p.cluster_id}">C#${p.cluster_id}${cLbl}${vMark}</button>` +
            resPill +
            `<span class="pill">V#${p.visitor_id ?? "?"}</span>`;
        } else {
          const srcPill =
            p.identity_kind === "visitor"
              ? `<span class="pill">V#${p.visitor_id ?? "?"}</span>`
              : `<span class="pill">unidentified</span>`;
          kindTag = `<span class="pill pill-warn">Chưa phân cụm</span>${srcPill}`;
        }
        const dimTxt = p.image_width && p.image_height ? `${p.image_width}×${p.image_height}` : "";
        const sharpTxt = p.sharpness != null ? `nét ${Math.round(p.sharpness)}` : "";
        const detTxt = p.det_score != null ? `det ${Number(p.det_score).toFixed(2)}` : "";
        const metaTxt = [dimTxt, sharpTxt, detTxt].filter(Boolean).join(" · ");
        const actions = isTrash
          ? `<button type="button" class="btn btn-ok btn-xs" data-gal-restore="${esc(p.trip_key)}">↩ Khôi phục</button>`
          : `
            <button type="button" class="btn btn-ghost btn-xs" data-gal-crop="${esc(p.trip_key)}" data-gal-url="${esc(p.image_url || "")}">✂ Cắt</button>
            <button type="button" class="btn btn-danger btn-xs" data-gal-trash="${esc(p.trip_key)}">🗑 Xóa</button>
          `;
        return `
          <article class="gallery-card" data-tk="${esc(p.trip_key)}">
            <input type="checkbox" class="photo-check" data-tk="${esc(p.trip_key)}" />
            ${p.ext ? `<span class="gallery-ext-tag ${extCls}">${esc(p.ext)}</span>` : ""}
            ${
              p.image_url
                ? `<img loading="lazy" src="${esc(imgSrc(p.image_url))}" alt="" />`
                : `<div style="height:150px;display:flex;align-items:center;justify-content:center;color:#777">No img</div>`
            }
            <div class="gallery-body">
              <div style="display:flex;align-items:center;gap:4px;flex-wrap:wrap">${kindTag}</div>
              <strong>${fmtTime(p.entered_at_ms)} · ${esc(p.floor_in_label)}→${esc(p.floor_out_label)}</strong>
              ${metaTxt ? `<span>${esc(metaTxt)}</span>` : ""}
              <div class="tile-actions">${actions}</div>
            </div>
          </article>
        `;
      })
      .join("");

    const syncGal = () => {
      $$("#photo-gallery .gallery-card").forEach((card) => {
        const tk = card.dataset.tk;
        const sel = state.selectedGalleryKeys.has(tk);
        card.classList.toggle("selected", sel);
        const cb = card.querySelector(".photo-check");
        if (cb) cb.checked = sel;
      });
      updateSelBtns();
    };

    $$("#photo-gallery .gallery-card").forEach((card) => {
      card.addEventListener("click", (e) => {
        if (e.target.closest("button")) return;
        const tk = card.dataset.tk;
        if (state.selectedGalleryKeys.has(tk)) state.selectedGalleryKeys.delete(tk);
        else state.selectedGalleryKeys.add(tk);
        syncGal();
      });
    });

    $$("#photo-gallery [data-gal-open-cid]").forEach((btn) => {
      btn.onclick = (e) => {
        e.stopPropagation();
        openDetail(Number(btn.dataset.galOpenCid));
      };
    });

    $$("#photo-gallery [data-gal-crop]").forEach((btn) => {
      btn.onclick = (e) => {
        e.stopPropagation();
        openCropModal(btn.dataset.galCrop, btn.dataset.galUrl, btn.dataset.galCrop);
      };
    });

    $$("#photo-gallery [data-gal-trash]").forEach((btn) => {
      btn.onclick = async (e) => {
        e.stopPropagation();
        await trashTripKeys([btn.dataset.galTrash], false);
      };
    });

    $$("#photo-gallery [data-gal-restore]").forEach((btn) => {
      btn.onclick = async (e) => {
        e.stopPropagation();
        await restoreTripKeys([btn.dataset.galRestore]);
      };
    });

    const totalPages = Math.max(1, Math.ceil(state.photoTotal / state.photoLimit));
    $("#photo-pagination").innerHTML =
      totalPages <= 1
        ? ""
        : `
        <button class="btn btn-ghost" id="photo-pg-prev" ${state.photoPage <= 0 ? "disabled" : ""}>← Trước</button>
        <span class="muted">Trang ${state.photoPage + 1} / ${totalPages}</span>
        <button class="btn btn-ghost" id="photo-pg-next" ${state.photoPage + 1 >= totalPages ? "disabled" : ""}>Sau →</button>
      `;
    const prev = $("#photo-pg-prev");
    const next = $("#photo-pg-next");
    if (prev) prev.onclick = () => { state.photoPage--; loadPhotos(); };
    if (next) next.onclick = () => { state.photoPage++; loadPhotos(); };
  }

  async function restoreTripKeys(tripKeys) {
    if (!tripKeys || !tripKeys.length) return;
    try {
      const res = await api("/api/photos/restore", {
        method: "POST",
        body: JSON.stringify({ trip_keys: tripKeys }),
      });
      toast(`Đã khôi phục ${res.restored} ảnh khỏi Thùng rác`);
      await Promise.all([loadSummary(), loadClusters(), loadPhotos()]);
    } catch (err) {
      toast(`Lỗi khôi phục: ${err.message}`);
    }
  }

  // ---- INTERACTIVE CANVAS CROP MODAL --------------------------------------

  function drawCropCanvas() {
    const c = state.crop;
    if (!c || !c.img) return;
    const canvas = $("#crop-canvas");
    const ctx2d = canvas.getContext("2d");
    ctx2d.clearRect(0, 0, canvas.width, canvas.height);
    ctx2d.drawImage(c.img, 0, 0, canvas.width, canvas.height);

    // Dim outside selection box.
    ctx2d.fillStyle = "rgba(0, 0, 0, 0.55)";
    ctx2d.fillRect(0, 0, canvas.width, canvas.height);

    const { x, y, w, h } = c.rect;
    if (w > 1 && h > 1) {
      ctx2d.save();
      ctx2d.beginPath();
      ctx2d.rect(x, y, w, h);
      ctx2d.clip();
      ctx2d.drawImage(c.img, 0, 0, canvas.width, canvas.height);
      ctx2d.restore();

      ctx2d.strokeStyle = "#4f8cff";
      ctx2d.lineWidth = 2;
      ctx2d.strokeRect(x + 1, y + 1, Math.max(0, w - 2), Math.max(0, h - 2));
    }

    const realW = Math.round(w / c.scale);
    const realH = Math.round(h / c.scale);
    $("#crop-readout").textContent = `Vùng cắt: ${realW}×${realH} px (gốc ${c.img.naturalWidth}×${c.img.naturalHeight})`;
  }

  function openCropModal(tripKey, imageUrl, label) {
    if (!tripKey || !imageUrl) return;
    const img = new Image();
    img.onload = () => {
      const maxDim = 480;
      const scale = Math.min(maxDim / img.naturalWidth, maxDim / img.naturalHeight, 2.5);
      const cw = Math.max(120, Math.round(img.naturalWidth * scale));
      const ch = Math.max(120, Math.round(img.naturalHeight * scale));
      const canvas = $("#crop-canvas");
      canvas.width = cw;
      canvas.height = ch;

      // Default centered 85% square (or full box).
      const side = Math.round(Math.min(cw, ch) * 0.85);
      state.crop = {
        tripKey,
        img,
        scale: cw / img.naturalWidth,
        dragging: false,
        startX: 0,
        startY: 0,
        rect: {
          x: Math.round((cw - side) / 2),
          y: Math.round((ch - side) / 2),
          w: side,
          h: side,
        },
      };
      $("#crop-meta").textContent = `${label || tripKey} — kéo chuột để chọn vùng mặt mong muốn`;
      drawCropCanvas();
      $("#crop-backdrop").classList.remove("hidden");
    };
    img.onerror = () => toast("Không tải được ảnh để cắt");
    img.src = imageUrl + (imageUrl.includes("?") ? "&" : "?") + "v=" + Date.now();
  }

  function bindCropCanvasEvents() {
    const canvas = $("#crop-canvas");
    const getPos = (e) => {
      const b = canvas.getBoundingClientRect();
      const sx = canvas.width / b.width;
      const sy = canvas.height / b.height;
      return {
        x: Math.max(0, Math.min(canvas.width, (e.clientX - b.left) * sx)),
        y: Math.max(0, Math.min(canvas.height, (e.clientY - b.top) * sy)),
      };
    };

    canvas.addEventListener("pointerdown", (e) => {
      if (!state.crop) return;
      canvas.setPointerCapture(e.pointerId);
      const p = getPos(e);
      state.crop.dragging = true;
      state.crop.startX = p.x;
      state.crop.startY = p.y;
      state.crop.rect = { x: p.x, y: p.y, w: 1, h: 1 };
      drawCropCanvas();
    });

    canvas.addEventListener("pointermove", (e) => {
      if (!state.crop || !state.crop.dragging) return;
      const p = getPos(e);
      let dx = p.x - state.crop.startX;
      let dy = p.y - state.crop.startY;
      if ($("#crop-square").checked) {
        const side = Math.max(Math.abs(dx), Math.abs(dy));
        dx = dx >= 0 ? side : -side;
        dy = dy >= 0 ? side : -side;
      }
      let x0 = dx >= 0 ? state.crop.startX : state.crop.startX + dx;
      let y0 = dy >= 0 ? state.crop.startY : state.crop.startY + dy;
      let x1 = dx >= 0 ? state.crop.startX + dx : state.crop.startX;
      let y1 = dy >= 0 ? state.crop.startY + dy : state.crop.startY;
      x0 = Math.max(0, x0);
      y0 = Math.max(0, y0);
      x1 = Math.min(canvas.width, x1);
      y1 = Math.min(canvas.height, y1);
      state.crop.rect = { x: x0, y: y0, w: Math.max(1, x1 - x0), h: Math.max(1, y1 - y0) };
      drawCropCanvas();
    });

    const endDrag = () => {
      if (state.crop) state.crop.dragging = false;
    };
    canvas.addEventListener("pointerup", endDrag);
    canvas.addEventListener("pointercancel", endDrag);

    $("#btn-crop-reset").onclick = () => {
      if (!state.crop) return;
      state.crop.rect = { x: 0, y: 0, w: canvas.width, h: canvas.height };
      drawCropCanvas();
    };
    const closeCrop = () => $("#crop-backdrop").classList.add("hidden");
    $("#crop-close").onclick = closeCrop;
    $("#btn-crop-cancel").onclick = closeCrop;
    $("#crop-backdrop").onclick = (e) => {
      if (e.target.id === "crop-backdrop") closeCrop();
    };

    $("#btn-crop-save").onclick = async () => {
      const c = state.crop;
      if (!c) return;
      const rx = Math.round(c.rect.x / c.scale);
      const ry = Math.round(c.rect.y / c.scale);
      const rw = Math.round(c.rect.w / c.scale);
      const rh = Math.round(c.rect.h / c.scale);
      if (rw < 16 || rh < 16) {
        toast("Vùng cắt quá nhỏ (tối thiểu 16×16 px)");
        return;
      }
      const btn = $("#btn-crop-save");
      btn.disabled = true;
      try {
        const res = await api("/api/photos/crop", {
          method: "POST",
          body: JSON.stringify({ trip_key: c.tripKey, x: rx, y: ry, w: rw, h: rh }),
        });
        state.imgVer = res.version || Date.now();
        toast(`Đã cắt ảnh thành ${res.width}×${res.height} px (nét ${Math.round(res.sharpness || 0)})`);
        closeCrop();
        await loadClusters();
        if (state.tab === "photos") await loadPhotos();
        if (state.currentCluster && !$("#modal-backdrop").classList.contains("hidden")) {
          await openDetail(state.currentCluster.cluster_id);
        }
      } catch (err) {
        toast(`Lỗi cắt ảnh: ${err.message}`);
      } finally {
        btn.disabled = false;
      }
    };
  }
  bindCropCanvasEvents();

  async function loadSuggestions() {
    const incVer = $("#review-include-verified")?.checked ? "1" : "0";
    const data = await api(`/api/suggestions?limit=40&include_verified=${incVer}`);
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
          ${
            item.cluster.cover_url
              ? `<img src="${esc(imgSrc(item.cluster.cover_url))}" alt="" onerror="this.replaceWith(Object.assign(document.createElement('span'),{className:'avatar-empty',textContent:'?'}))" />`
              : `<span class="avatar-empty">?</span>`
          }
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

  function getExpandableResidentIds() {
    return (state.residentsDetailItems || [])
      .filter((r) => (r.cabin_embeddings || []).length > 0)
      .map((r) => Number(r.id));
  }

  function updateToggleAllResidentsBtn() {
    const btn = $("#btn-toggle-all-residents");
    if (!btn) return;
    const expandable = getExpandableResidentIds();
    if (!expandable.length) {
      btn.disabled = true;
      btn.textContent = "Mở tất cả";
      return;
    }
    btn.disabled = false;
    const allExpanded = expandable.every((rid) => state.expandedResidentIds.has(rid));
    btn.textContent = allExpanded ? "Thu gọn tất cả" : "Mở tất cả";
  }

  function setResidentCardExpanded(card, expanded) {
    if (!card) return;
    const rid = Number(card.dataset.rid);
    const head = card.querySelector("[data-toggle-rid]");
    const wrap = card.querySelector(".resident-cabin-wrap");
    if (!head || !wrap) return;
    if (expanded) state.expandedResidentIds.add(rid);
    else state.expandedResidentIds.delete(rid);
    card.classList.toggle("is-expanded", expanded);
    wrap.classList.toggle("hidden", !expanded);
    head.setAttribute("aria-expanded", expanded ? "true" : "false");
  }

  async function loadResidentsDetail() {
    const data = await api("/api/residents/detail");
    const items = data.items || [];
    state.residentsDetailItems = items;
    const validExpandable = new Set(getExpandableResidentIds());
    for (const rid of Array.from(state.expandedResidentIds)) {
      if (!validExpandable.has(rid)) state.expandedResidentIds.delete(rid);
    }
    $("#badge-residents").textContent = items.length;
    const host = $("#residents-list");
    if (!items.length) {
      host.innerHTML = `<div class="muted">Không tìm thấy cư dân nào trong residents.db.</div>`;
      updateToggleAllResidentsBtn();
      return;
    }
    host.innerHTML = items
      .map((r) => {
        const rid = Number(r.id);
        const idUrl = (r.id_photo_urls || [])[0] || "";
        const idAvatarHtml = idUrl
          ? `<img class="resident-id-avatar" loading="lazy" src="${esc(idUrl)}" alt="id_photo" title="Ảnh gốc đăng ký (id_photo)" />`
          : "";
        const samples = r.cabin_embeddings || [];
        const hasSamples = samples.length > 0;
        const isExpanded = hasSamples && state.expandedResidentIds.has(rid);
        const samplesHtml = hasSamples
          ? `<div class="resident-cabin-wrap${isExpanded ? "" : " hidden"}"><div class="cabin-samples">${samples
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
                    <button class="btn btn-danger btn-xs" data-del-rid="${rid}" data-del-eid="${s.id}">✕ Xóa</button>
                  </div>
                </div>
              `
              )
              .join("")}</div></div>`
          : "";

        const headAttrs = hasSamples
          ? `class="resident-card-head collapsible" role="button" tabindex="0" aria-expanded="${isExpanded ? "true" : "false"}" data-toggle-rid="${rid}" title="Bấm để mở rộng / thu gọn ${samples.length} mẫu ảnh cabin"`
          : `class="resident-card-head"`;
        const chevronHtml = hasSamples
          ? `<span class="resident-chevron" aria-hidden="true">▸</span>`
          : "";

        return `
          <article class="resident-card${isExpanded ? " is-expanded" : ""}" data-rid="${rid}">
            <div ${headAttrs}>
              <div class="resident-card-title">
                ${idAvatarHtml}
                <div>
                  <h3>#${rid} ${esc(r.name)}</h3>
                  <div class="muted" style="font-size:12px">
                    Tầng ${esc(r.home_floor_label)}/${esc(r.secondary_floor_label)} · ${esc(r.role || "staff")} · Khớp: ${r.match_count || 0} lần
                  </div>
                </div>
              </div>
              <div class="resident-card-right">
                <div class="person-tags" style="margin:0">
                  <span class="pill pill-blue">id_photo: ${r.id_photo_count}</span>
                  <span class="pill ${r.cabin_count > 0 ? "pill-ok" : ""}">cabin: ${r.cabin_count}</span>
                </div>
                ${chevronHtml}
              </div>
            </div>
            ${samplesHtml}
          </article>
        `;
      })
      .join("");

    $$("#residents-list [data-toggle-rid]").forEach((head) => {
      const toggle = () => {
        const card = head.closest(".resident-card");
        const rid = Number(head.dataset.toggleRid);
        setResidentCardExpanded(card, !state.expandedResidentIds.has(rid));
        updateToggleAllResidentsBtn();
      };
      head.addEventListener("click", toggle);
      head.addEventListener("keydown", (e) => {
        if (e.key === "Enter" || e.key === " ") {
          e.preventDefault();
          toggle();
        }
      });
    });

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

    updateToggleAllResidentsBtn();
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

    const resEval = data.resident_eval;
    let resEvalHtml = "";
    if (resEval && resEval.ready) {
      const idByThr = new Map((resEval.rows_id_only || []).map((r) => [r.threshold, r]));
      const resRows = (resEval.rows_current || [])
        .map((r) => {
          const base = idByThr.get(r.threshold);
          const baseTar = base ? `${base.tar_pct.toFixed(1)}%` : "-";
          const baseFar = base ? `${base.stranger_far_pct.toFixed(2)}%` : "-";
          const hi = r.threshold === 0.4 || r.threshold === 0.42 ? "highlight" : "";
          return `
            <tr class="${hi}">
              <td><strong>${r.threshold.toFixed(2)}</strong></td>
              <td>${baseTar} <span class="muted">(FAR ${baseFar})</span></td>
              <td><strong>${r.tar_pct.toFixed(1)}%</strong> (${r.tp}/${resEval.genuine_probes})</td>
              <td>${r.wrong_resident}</td>
              <td>${r.stranger_far_pct.toFixed(2)}% (${r.stranger_fp}/${resEval.stranger_probes})</td>
            </tr>
          `;
        })
        .join("");
      resEvalHtml = `
        <h3 style="margin-top:22px;margin-bottom:6px">Đánh giá Nhận diện Cư dân (<code>residents.db</code> trên tập đã xác nhận)</h3>
        <div class="muted" style="margin-bottom:8px">
          Cư dân liên kết: <strong>${resEval.linked_residents}/${resEval.active_residents}</strong> (${resEval.genuine_probes} mẫu) ·
          Người lạ verified: <strong>${resEval.stranger_people}</strong> (${resEval.stranger_probes} mẫu) ·
          DB hiện có: <strong>${resEval.id_photo_embeddings}</strong> <code>id_photo</code> + <strong>${resEval.cabin_embeddings}</strong> <code>cabin</code> ·
          Margin top-2: <code>${resEval.margin}</code>
        </div>
        <table>
          <thead>
            <tr>
              <th>Ngưỡng</th>
              <th>Chỉ <code>id_photo</code> (Baseline)</th>
              <th>DB hiện tại (<code>id_photo + cabin</code>) TAR</th>
              <th>Nhầm cư dân khác</th>
              <th>Stranger-FAR (Người lạ vượt ngưỡng)</th>
            </tr>
          </thead>
          <tbody>${resRows}</tbody>
        </table>
      `;
    }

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
      ${resEvalHtml}
    `;
  }

  // Event bindings
  $$(".tab").forEach((btn) => {
    btn.onclick = () => {
      state.tab = btn.dataset.tab;
      $$(".tab").forEach((t) => t.classList.toggle("active", t === btn));
      $$(".view").forEach((v) => v.classList.toggle("active", v.id === `view-${state.tab}`));
      window.scrollTo({ top: 0 });
      if (state.tab === "photos") loadPhotos();
      if (state.tab === "review") loadSuggestions();
      if (state.tab === "residents") loadResidentsDetail();
      if (state.tab === "benchmark") loadBenchmark();
    };
  });

  $("#thr-slider").oninput = (e) => {
    $("#thr-val").textContent = Number(e.target.value).toFixed(2);
  };

  $("#btn-download-backup").onclick = () => {
    window.location.href = "/api/labels/backup";
    toast("Đang tải bản sao lưu people_labels.db...");
  };

  $("#btn-sync-new").onclick = async () => {
    const btn = $("#btn-sync-new");
    btn.disabled = true;
    btn.textContent = "Đang nạp...";
    try {
      const res = await api("/api/sync-new-visitors", {
        method: "POST",
        body: JSON.stringify({
          threshold: Number($("#thr-slider").value),
          min_sharpness: Number($("#min-sharpness").value || 0),
          min_quality: Number($("#min-quality").value || 0),
          min_det_score: Number($("#min-det-score").value || 0),
          since_date: $("#since-date").value || "",
        }),
      });
      if (res.new_visitors === 0 && res.updated_existing_clusters === 0) {
        toast("Không có khách mới nào đạt bộ lọc hiện tại");
      } else {
        const parts = [];
        if (res.new_visitors > 0) {
          parts.push(`nạp ${res.new_visitors} khách mới → ${res.new_clusters} cụm mới`);
        }
        if (res.updated_existing_clusters > 0) {
          parts.push(`cập nhật ${res.updated_existing_clusters} cụm cũ có lượt đi mới`);
        }
        toast(`Đã ${parts.join(", ")} (${res.duration_ms} ms)`);
      }
      await Promise.all([loadSummary(), loadClusters()]);
      if (state.tab === "review") await loadSuggestions();
    } catch (err) {
      toast(`Lỗi nạp khách mới: ${err.message}`);
    } finally {
      btn.disabled = false;
      btn.textContent = "+ Nạp khách mới";
    }
  };

  $("#btn-recluster").onclick = async () => {
    if (
      !window.confirm(
        "Chạy gom cụm lại cho các cụm CHƯA xác nhận?\n\n" +
          "• Toàn bộ các cụm Đã xác nhận (verified) sẽ được KHÓA NGUYÊN (không tách, không hút người lạ, giữ nguyên #ID).\n" +
          "• Hệ thống sẽ tự động sao lưu db/people_labels.db trước khi gom lại."
      )
    ) {
      return;
    }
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
      const lockedTxt =
        res.frozen_verified_clusters > 0
          ? ` · giữ nguyên ${res.frozen_verified_clusters} cụm đã xác nhận`
          : "";
      toast(`Xong: ${res.visitor_count} visitors → ${res.cluster_count} cụm${lockedTxt} (${res.duration_ms} ms)`);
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
          resident_id_code: $("#f-resident-code").value,
          role: $("#f-role").value,
          priority_floor: $("#f-priority-floor").value,
          secondary_floor: $("#f-secondary-floor").value,
          note: $("#f-note").value,
          linked_resident_id: rawRes ? Number(rawRes) : null,
          verified: $("#f-verified").checked,
          hidden: $("#f-hidden").checked,
        }),
      });
      toast("Đã lưu thông tin vào DB POC");
      $("#modal-backdrop").classList.add("hidden");
      await Promise.all([loadSummary(), loadClusters()]);
    } catch (err) {
      toast(`Lỗi: ${friendlyApiError(err.message)}`);
    }
  };

  $("#btn-sync-face-core").onclick = async () => {
    if (!state.currentCluster) return;
    const name = $("#f-name").value.trim();
    const residentCode = $("#f-resident-code").value.trim();
    const role = $("#f-role").value;
    const priorityFloor = $("#f-priority-floor").value.trim();
    const secondaryFloor = $("#f-secondary-floor").value.trim();

    if (!name) {
      toast("Vui lòng nhập Name");
      $("#f-name").focus();
      return;
    }
    if (!/^[a-zA-Z0-9_-]+$/.test(residentCode)) {
      toast("Resident ID bắt buộc (chỉ gồm chữ, số, '-' hoặc '_')");
      $("#f-resident-code").focus();
      return;
    }
    if (!priorityFloor) {
      toast("Vui lòng chọn Priority floor");
      $("#f-priority-floor").focus();
      return;
    }
    if (secondaryFloor && secondaryFloor.toLowerCase() === priorityFloor.toLowerCase()) {
      toast("Secondary floor phải khác Priority floor");
      $("#f-secondary-floor").focus();
      return;
    }

    const btn = $("#btn-sync-face-core");
    const prevText = btn.textContent;
    btn.disabled = true;
    btn.textContent = "Đang đồng bộ...";
    try {
      const res = await api(`/api/clusters/${state.currentCluster.cluster_id}/sync-face-core`, {
        method: "POST",
        body: JSON.stringify({
          name,
          resident_id_code: residentCode,
          role,
          priority_floor: priorityFloor,
          secondary_floor: secondaryFloor,
          note: $("#f-note").value,
          trip_keys: Array.from(state.selectedTripKeys),
        }),
      });
      const verb = res.action === "created" ? "Đã đăng ký mới" : "Đã cập nhật";
      const embN = res.enroll?.embeddings ?? 0;
      const cabNote = res.cabin_restored > 0 ? ` · giữ nguyên ${res.cabin_restored} mẫu cabin` : "";
      const errNote = res.enroll?.error ? ` (lỗi enroll: ${res.enroll.error})` : "";
      toast(`${verb} trên trang chính (${embN} vector id_photo${cabNote})${errNote}`);
      await Promise.all([loadResidents(), loadSummary(), loadClusters()]);
      if (res.cluster_id) {
        await openDetail(res.cluster_id);
      }
    } catch (err) {
      toast(`Lỗi đồng bộ: ${friendlyApiError(err.message)}`);
    } finally {
      btn.disabled = false;
      updateSyncFaceCoreBtn();
      if (!btn.textContent) btn.textContent = prevText;
    }
  };

  $("#btn-split-selected").onclick = async () => {
    if (!state.currentCluster || state.selectedTripKeys.size === 0) return;
    await splitTripKeys(Array.from(state.selectedTripKeys));
  };

  $("#btn-detail-trash-selected").onclick = async () => {
    if (state.selectedTripKeys.size === 0) return;
    await trashTripKeys(Array.from(state.selectedTripKeys), true);
  };

  const moveSearchInput = $("#move-target-search");
  moveSearchInput.addEventListener("focus", () => {
    // If a cluster was already chosen, select text so user can immediately type a new query.
    if ($("#move-target-cluster").value) {
      moveSearchInput.select();
    }
    state.moveHighlightIdx = -1;
    renderMoveDropdown($("#move-target-cluster").value ? "" : moveSearchInput.value);
  });
  moveSearchInput.addEventListener("input", () => {
    $("#move-target-cluster").value = "";
    $("#move-target-clear").classList.toggle("hidden", !moveSearchInput.value);
    state.moveHighlightIdx = 0;
    updateMoveActionBtn();
    renderMoveDropdown(moveSearchInput.value);
  });
  moveSearchInput.addEventListener("keydown", (e) => {
    const dd = $("#move-target-dropdown");
    if (dd.classList.contains("hidden")) return;
    const matches = filterMoveOptions($("#move-target-cluster").value ? "" : moveSearchInput.value).slice(0, 150);
    if (e.key === "ArrowDown") {
      e.preventDefault();
      if (matches.length) {
        state.moveHighlightIdx = (state.moveHighlightIdx + 1) % matches.length;
        renderMoveDropdown($("#move-target-cluster").value ? "" : moveSearchInput.value);
        dd.querySelector(".move-picker-item.active")?.scrollIntoView({ block: "nearest" });
      }
    } else if (e.key === "ArrowUp") {
      e.preventDefault();
      if (matches.length) {
        state.moveHighlightIdx = (state.moveHighlightIdx - 1 + matches.length) % matches.length;
        renderMoveDropdown($("#move-target-cluster").value ? "" : moveSearchInput.value);
        dd.querySelector(".move-picker-item.active")?.scrollIntoView({ block: "nearest" });
      }
    } else if (e.key === "Enter") {
      e.preventDefault();
      const idx = state.moveHighlightIdx >= 0 ? state.moveHighlightIdx : 0;
      if (matches[idx]) setMoveTarget(matches[idx]);
    } else if (e.key === "Escape") {
      dd.classList.add("hidden");
    }
  });
  moveSearchInput.addEventListener("blur", () => {
    setTimeout(() => $("#move-target-dropdown").classList.add("hidden"), 120);
  });
  $("#move-target-clear").onclick = () => {
    setMoveTarget(null);
    moveSearchInput.focus();
  };

  $("#btn-move-selected").onclick = async () => {
    if (!state.currentCluster) return;
    const targetCid = Number($("#move-target-cluster").value || 0);
    if (!targetCid) return;
    const selectedKeys = Array.from(state.selectedTripKeys);
    try {
      if (selectedKeys.length === 0) {
        await api("/api/clusters/merge", {
          method: "POST",
          body: JSON.stringify({
            cluster_a: state.currentCluster.cluster_id,
            cluster_b: targetCid,
            keep_cluster_id: targetCid,
          }),
        });
        toast(`Đã gộp cả cụm #${state.currentCluster.cluster_id} vào cụm #${targetCid}`);
        $("#modal-backdrop").classList.add("hidden");
      } else {
        const res = await api(`/api/clusters/${state.currentCluster.cluster_id}/move`, {
          method: "POST",
          body: JSON.stringify({
            trip_keys: selectedKeys,
            target_cluster_id: targetCid,
          }),
        });
        toast(`Đã chuyển ${selectedKeys.length} ảnh sang cụm #${targetCid}`);
        if (res.stay_cluster_id) {
          await reloadDetailKeepScroll(res.stay_cluster_id);
        } else {
          $("#modal-backdrop").classList.add("hidden");
        }
      }
      await Promise.all([loadSummary(), loadClusters()]);
      if (state.tab === "review") await loadSuggestions();
    } catch (err) {
      toast(`Lỗi chuyển cụm: ${friendlyApiError(err.message)}`);
    }
  };

  // Photo Gallery & Trash bindings
  $("#photo-kind").onchange = () => { state.photoPage = 0; loadPhotos(); };
  $("#photo-ext").onchange = () => { state.photoPage = 0; loadPhotos(); };
  $("#photo-min-det").onchange = () => { state.photoPage = 0; loadPhotos(); };
  $("#photo-since-date").onchange = () => { state.photoPage = 0; loadPhotos(); };

  const galSearchInput = $("#gal-target-search");
  galSearchInput.addEventListener("focus", () => {
    if ($("#gal-target-cluster").value) galSearchInput.select();
    state.galHighlightIdx = -1;
    renderGalDropdown($("#gal-target-cluster").value ? "" : galSearchInput.value);
  });
  galSearchInput.addEventListener("input", () => {
    $("#gal-target-cluster").value = "";
    $("#gal-target-clear").classList.toggle("hidden", !galSearchInput.value);
    state.galHighlightIdx = 0;
    updateGalClusterBtns();
    renderGalDropdown(galSearchInput.value);
  });
  galSearchInput.addEventListener("keydown", (e) => {
    const dd = $("#gal-target-dropdown");
    if (dd.classList.contains("hidden")) return;
    const matches = filterGalOptions($("#gal-target-cluster").value ? "" : galSearchInput.value).slice(0, 150);
    if (e.key === "ArrowDown") {
      e.preventDefault();
      if (matches.length) {
        state.galHighlightIdx = (state.galHighlightIdx + 1) % matches.length;
        renderGalDropdown($("#gal-target-cluster").value ? "" : galSearchInput.value);
        dd.querySelector(".move-picker-item.active")?.scrollIntoView({ block: "nearest" });
      }
    } else if (e.key === "ArrowUp") {
      e.preventDefault();
      if (matches.length) {
        state.galHighlightIdx = (state.galHighlightIdx - 1 + matches.length) % matches.length;
        renderGalDropdown($("#gal-target-cluster").value ? "" : galSearchInput.value);
        dd.querySelector(".move-picker-item.active")?.scrollIntoView({ block: "nearest" });
      }
    } else if (e.key === "Enter") {
      e.preventDefault();
      const idx = state.galHighlightIdx >= 0 ? state.galHighlightIdx : 0;
      if (matches[idx]) setGalTarget(matches[idx]);
    } else if (e.key === "Escape") {
      dd.classList.add("hidden");
    }
  });
  galSearchInput.addEventListener("blur", () => {
    setTimeout(() => $("#gal-target-dropdown").classList.add("hidden"), 120);
  });
  $("#gal-target-clear").onclick = () => {
    setGalTarget(null);
    galSearchInput.focus();
  };

  $("#btn-gal-assign").onclick = async () => {
    const keys = Array.from(state.selectedGalleryKeys);
    const targetCid = Number($("#gal-target-cluster").value || 0);
    if (!keys.length || !targetCid) return;
    const btn = $("#btn-gal-assign");
    btn.disabled = true;
    try {
      const res = await api("/api/photos/assign", {
        method: "POST",
        body: JSON.stringify({ trip_keys: keys, target_cluster_id: targetCid }),
      });
      const skipTxt = res.skipped_resident > 0 ? ` (bỏ qua ${res.skipped_resident} ảnh cư dân)` : "";
      toast(`Đã gán ảnh vào cụm #${targetCid}${skipTxt}`);
      await Promise.all([loadSummary(), loadClusters(), loadPhotos(true)]);
    } catch (err) {
      toast(`Lỗi gán cụm: ${friendlyApiError(err.message)}`);
    } finally {
      updateGalClusterBtns();
    }
  };

  $("#btn-gal-create").onclick = async () => {
    const keys = Array.from(state.selectedGalleryKeys);
    if (!keys.length) return;
    const displayName = $("#gal-new-name").value.trim();
    const verified = $("#gal-new-verified").checked;
    const btn = $("#btn-gal-create");
    btn.disabled = true;
    try {
      const res = await api("/api/photos/create-cluster", {
        method: "POST",
        body: JSON.stringify({
          trip_keys: keys,
          display_name: displayName,
          verified,
        }),
      });
      const nameTxt = displayName ? ` (${displayName})` : "";
      toast(`Đã tạo cụm mới #${res.cluster_id}${nameTxt}`);
      $("#gal-new-name").value = "";
      $("#gal-new-verified").checked = false;
      await Promise.all([loadSummary(), loadClusters(), loadPhotos(true)]);
    } catch (err) {
      toast(`Lỗi tạo cụm mới: ${friendlyApiError(err.message)}`);
    } finally {
      updateGalClusterBtns();
    }
  };

  $("#btn-gal-clear-sel").onclick = () => {
    state.selectedGalleryKeys.clear();
    $$("#photo-gallery .gallery-card").forEach((card) => {
      card.classList.remove("selected");
      const cb = card.querySelector(".photo-check");
      if (cb) cb.checked = false;
    });
    $("#btn-photo-trash-sel").disabled = true;
    $("#btn-photo-trash-sel").textContent = "🗑 Xóa vào Thùng rác";
    $("#btn-photo-restore-sel").disabled = true;
    $("#btn-photo-restore-sel").textContent = "↩ Khôi phục đã chọn";
    updateGalClusterBtns();
  };

  $("#btn-gal-trash-sel").onclick = async () => {
    await trashTripKeys(Array.from(state.selectedGalleryKeys), false);
  };

  $("#btn-photo-select-all").onclick = () => {
    const allSelected =
      state.photos.length > 0 && state.selectedGalleryKeys.size === state.photos.length;
    state.selectedGalleryKeys.clear();
    if (!allSelected) {
      state.photos.forEach((p) => state.selectedGalleryKeys.add(p.trip_key));
    }
    $$("#photo-gallery .gallery-card").forEach((card) => {
      const sel = state.selectedGalleryKeys.has(card.dataset.tk);
      card.classList.toggle("selected", sel);
      const cb = card.querySelector(".photo-check");
      if (cb) cb.checked = sel;
    });
    const n = state.selectedGalleryKeys.size;
    $("#btn-photo-trash-sel").disabled = n === 0;
    $("#btn-photo-trash-sel").textContent =
      n > 0 ? `🗑 Xóa ${n} ảnh vào Thùng rác` : "🗑 Xóa vào Thùng rác";
    $("#btn-photo-restore-sel").disabled = n === 0;
    $("#btn-photo-restore-sel").textContent =
      n > 0 ? `↩ Khôi phục ${n} ảnh` : "↩ Khôi phục đã chọn";
    updateGalClusterBtns();
  };

  $("#btn-photo-trash-sel").onclick = async () => {
    await trashTripKeys(Array.from(state.selectedGalleryKeys), false);
  };

  $("#btn-photo-restore-sel").onclick = async () => {
    await restoreTripKeys(Array.from(state.selectedGalleryKeys));
  };

  $("#btn-photo-empty-trash").onclick = async () => {
    if (
      !window.confirm(
        "Xóa VĨNH VIỄN toàn bộ file ảnh trong Thùng rác khỏi ổ đĩa và gỡ liên kết trong traffic.db?\n" +
          "(Thống kê lượt đi passenger_trips vẫn được giữ nguyên; hành động này không thể hoàn tác.)"
      )
    ) {
      return;
    }
    const btn = $("#btn-photo-empty-trash");
    btn.disabled = true;
    try {
      const res = await api("/api/photos/empty-trash", { method: "POST", body: "{}" });
      toast(
        `Đã dọn vĩnh viễn ${res.deleted_files} file ảnh ` +
          `(xóa ${res.deleted_visitors} visitor rỗng)`
      );
      await Promise.all([loadSummary(), loadClusters(), loadPhotos()]);
    } catch (err) {
      toast(`Lỗi dọn thùng rác: ${err.message}`);
    } finally {
      btn.disabled = false;
    }
  };

  $("#f-resident").onchange = () => {
    const raw = $("#f-resident").value;
    if (state.currentCluster && raw) {
      applyResidentFormFields(state.currentCluster, Number(raw));
    }
    updatePromoteBtn();
    updateSyncFaceCoreBtn();
  };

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
      const linkedSuffix = res.linked ? " · đã chuyển cụm sang Cư dân" : "";
      toast(
        `Đã lưu ${res.added} mẫu góc cabin vào residents.db ` +
          `(bỏ qua trùng: ${res.skipped_duplicate}, tổng cabin: ${res.total_cabin})${linkedSuffix}`
      );
      const nextCid = res.cluster_id || state.currentCluster.cluster_id;
      await Promise.all([
        loadSummary(),
        loadClusters(),
        loadAllClusterOptions(),
        openDetail(nextCid),
      ]);
      if (state.tab === "residents") await loadResidentsDetail();
      if (state.tab === "photos") await loadPhotos(true);
    } catch (err) {
      toast(`Lỗi lưu mẫu: ${err.message}`);
    } finally {
      updatePromoteBtn();
    }
  };

  function countSelectedSyncKeys() {
    let n = 0;
    if (!state.syncSelectedKeys) return 0;
    for (const s of state.syncSelectedKeys.values()) n += s.size;
    return n;
  }

  function updateSyncPreviewConfirmBtn() {
    const btn = $("#btn-sync-confirm-selected");
    const cntEl = $("#sync-selected-count");
    const total = countSelectedSyncKeys();
    if (cntEl) cntEl.textContent = String(total);
    if (btn) {
      btn.disabled = total === 0;
      btn.textContent = `Xác nhận nạp ${total} ảnh đã chọn`;
    }
  }

  function renderSyncReport(res) {
    const reportEl = $("#residents-sync-report");
    const isDry = Boolean(res.dry_run);
    const items = res.items || [];
    const totalBlocked =
      (res.skipped_impostor_resident || 0) + (res.skipped_impostor_stranger || 0);
    const modeTitle = isDry
      ? "Xem trước đồng bộ mẫu cabin (chưa ghi DB)"
      : "Đã đồng bộ mẫu cabin vào residents.db";
    const fromTripsSuffix =
      res.added_from_resident_trips > 0
        ? ` (gồm ${res.added_from_resident_trips} từ lượt cư dân)`
        : "";

    if (isDry) {
      state.syncPreview = res;
      state.syncSelectedKeys = new Map();
      for (const it of items) {
        const s = new Set();
        for (const c of it.selected_candidates || []) {
          if (c.candidate_key) s.add(c.candidate_key);
        }
        state.syncSelectedKeys.set(Number(it.resident_id), s);
      }
    }

    const cardsHtml = items
      .map((it) => {
        const rid = Number(it.resident_id);
        const selSet = isDry && state.syncSelectedKeys ? state.syncSelectedKeys.get(rid) || new Set() : null;
        const idUrls = it.id_photo_urls || [];
        const cabinUrls = it.cabin_photo_urls || [];
        const cands = it.selected_candidates || [];
        const blocked = it.blocked_candidates || [];

        const idThumbUrl = idUrls[0] || "";
        const idThumbsHtml = idThumbUrl
          ? `<div class="sync-ref-sub">Ảnh gốc đăng ký</div>
             <div class="sync-ref-thumbs"><img class="sync-ref-thumb is-id" loading="lazy" src="${esc(idThumbUrl)}" alt="id_photo" /></div>`
          : `<div class="sync-ref-sub">Chưa thấy file ảnh gốc trên đĩa (<code>id_photo: ${it.id_photo_count || 0}</code>)</div>`;

        const cabinThumbsHtml = cabinUrls.length
          ? `<div class="sync-ref-sub">Ảnh cabin hiện có (${cabinUrls.length})</div>
             <div class="sync-ref-thumbs">${cabinUrls
               .map((u) => `<img class="sync-ref-thumb" loading="lazy" src="${esc(u)}" alt="cabin" />`)
               .join("")}</div>`
          : "";

        const candsHtml = cands.length
          ? `<div class="sync-cand-grid">${cands
              .map((c) => {
                const ckey = c.candidate_key || "";
                const checked = !isDry || (selSet && selSet.has(ckey));
                const srcBadge =
                  c.source_kind === "resident_trip"
                    ? `<span class="pill pill-ok" style="font-size:10px;padding:1px 6px">Lượt cư dân</span>`
                    : `<span class="pill pill-blue" style="font-size:10px;padding:1px 6px">Cụm visitor</span>`;
                const trashBtn =
                  isDry && c.trip_key
                    ? `<button class="btn btn-danger btn-xs" data-sync-trash-tk="${esc(c.trip_key)}" data-sync-trash-rid="${rid}" data-sync-trash-key="${esc(ckey)}" title="Chuyển ảnh này vào Thùng rác để lần sau không hiện lại">Thùng rác</button>`
                    : "";
                return `
                  <div class="sync-cand-tile ${checked ? "" : "unchecked"}" data-sync-tile="${esc(ckey)}" data-sync-rid="${rid}">
                    ${
                      isDry
                        ? `<input type="checkbox" class="sync-cand-check" data-sync-chk-rid="${rid}" data-sync-chk-key="${esc(ckey)}" ${checked ? "checked" : ""} />`
                        : ""
                    }
                    ${
                      c.image_url
                        ? `<img class="sync-cand-img" loading="lazy" src="${esc(c.image_url)}" alt="" data-sync-img-rid="${rid}" data-sync-img-key="${esc(ckey)}" />`
                        : `<div class="cabin-sample-empty" style="height:116px">Không ảnh</div>`
                    }
                    <div class="sync-cand-meta">
                      <div>${srcBadge}</div>
                      <div class="muted">Q ${c.quality != null ? c.quality : "-"} · khớp ${c.own_sim != null ? c.own_sim : "-"}</div>
                      ${trashBtn}
                    </div>
                  </div>
                `;
              })
              .join("")}</div>`
          : `<div class="muted" style="font-size:12px">Không có ảnh ứng viên mới đạt chuẩn (trùng góc: ${it.skipped_duplicate || 0}, chặn Impostor Guard: ${(it.skipped_impostor_resident || 0) + (it.skipped_impostor_stranger || 0)}).</div>`;

        const blockedHtml = blocked.length
          ? `<details class="sync-blocked-details">
              <summary>Ảnh bị Impostor Guard chặn (${blocked.length}) — chỉ xem (không cho ép nạp)</summary>
              <div class="sync-cand-grid">
                ${blocked
                  .map(
                    (b) => `
                    <div class="sync-cand-tile is-blocked">
                      ${
                        b.image_url
                          ? `<img class="sync-cand-img" loading="lazy" src="${esc(b.image_url)}" alt="" />`
                          : `<div class="cabin-sample-empty" style="height:116px">Không ảnh</div>`
                      }
                      <div class="sync-cand-meta">
                        <div class="sync-cand-reason">Gần ${esc(b.conflict_label || "người khác")} (${b.conflict_sim})</div>
                        <div class="muted">Khớp cư dân này: ${b.own_sim != null ? b.own_sim : "-"} · Q ${b.quality != null ? b.quality : "-"}</div>
                      </div>
                    </div>
                  `
                  )
                  .join("")}
              </div>
            </details>`
          : "";

        return `
          <div class="sync-res-card">
            <div class="sync-res-grid">
              <div class="sync-res-ref">
                <div style="font-weight:700">#${rid} ${esc(it.resident_name || "#" + rid)}</div>
                <div class="muted" style="font-size:11.5px;margin-top:2px">
                  Tầng ${esc(it.home_floor_label || "-")}/${esc(it.secondary_floor_label || "-")} · thêm <strong>+${it.added}</strong> (tổng cabin: ${it.total_cabin})
                </div>
                ${idThumbsHtml}
                ${cabinThumbsHtml}
              </div>
              <div class="sync-res-cands">
                <div style="font-size:12px;font-weight:600;margin-bottom:8px">
                  ${isDry ? `Ảnh ứng viên sắp thêm (${cands.length})` : `Ảnh vừa nạp vào cabin (${cands.length})`}
                </div>
                ${candsHtml}
                ${blockedHtml}
              </div>
            </div>
          </div>
        `;
      })
      .join("");

    const dryActionsHtml = isDry
      ? `<div class="sync-preview-actions">
          <button id="btn-sync-select-all" class="btn btn-ghost btn-xs">Chọn tất cả</button>
          <button id="btn-sync-clear-all" class="btn btn-ghost btn-xs">Bỏ chọn</button>
          <button id="btn-sync-confirm-selected" class="btn btn-ok btn-sm">Xác nhận nạp ${res.added} ảnh đã chọn</button>
          <button id="btn-sync-close" class="btn btn-ghost btn-xs">Đóng</button>
        </div>`
      : `<div class="sync-preview-actions">
          <button id="btn-sync-close" class="btn btn-ghost btn-xs">Đóng</button>
        </div>`;

    reportEl.innerHTML = `
      <div class="sync-preview-head">
        <div>
          <strong>${modeTitle}</strong>
          <div class="muted" style="font-size:12px;margin-top:2px">
            ${res.residents_processed} cư dân · ${isDry ? `đang chọn <strong id="sync-selected-count">${res.added}</strong>/${res.added}` : `+${res.added}`} mẫu${fromTripsSuffix} · chặn Impostor Guard: ${totalBlocked}
          </div>
        </div>
        ${dryActionsHtml}
      </div>
      ${
        cardsHtml
          ? `<div class="sync-res-list">${cardsHtml}</div>`
          : `<div class="muted">Chưa có cụm verified hoặc lượt cư dân nào có ảnh ứng viên để đồng bộ.</div>`
      }
    `;
    reportEl.classList.remove("hidden");

    const closeBtn = $("#btn-sync-close");
    if (closeBtn) {
      closeBtn.onclick = () => reportEl.classList.add("hidden");
    }

    if (isDry) {
      updateSyncPreviewConfirmBtn();

      const toggleKey = (rid, ckey, checked) => {
        if (!state.syncSelectedKeys.has(rid)) state.syncSelectedKeys.set(rid, new Set());
        const s = state.syncSelectedKeys.get(rid);
        if (checked) s.add(ckey);
        else s.delete(ckey);
        const tile = reportEl.querySelector(
          `.sync-cand-tile[data-sync-rid="${rid}"][data-sync-tile="${CSS.escape(ckey)}"]`
        );
        if (tile) tile.classList.toggle("unchecked", !checked);
        updateSyncPreviewConfirmBtn();
      };

      reportEl.querySelectorAll(".sync-cand-check").forEach((chk) => {
        chk.onchange = () => {
          toggleKey(Number(chk.dataset.syncChkRid), chk.dataset.syncChkKey, chk.checked);
        };
      });
      reportEl.querySelectorAll(".sync-cand-img[data-sync-img-key]").forEach((img) => {
        img.onclick = () => {
          const rid = Number(img.dataset.syncImgRid);
          const ckey = img.dataset.syncImgKey;
          const chk = reportEl.querySelector(
            `.sync-cand-check[data-sync-chk-rid="${rid}"][data-sync-chk-key="${CSS.escape(ckey)}"]`
          );
          if (chk) {
            chk.checked = !chk.checked;
            toggleKey(rid, ckey, chk.checked);
          }
        };
      });

      const selAllBtn = $("#btn-sync-select-all");
      if (selAllBtn) {
        selAllBtn.onclick = () => {
          reportEl.querySelectorAll(".sync-cand-check").forEach((chk) => {
            chk.checked = true;
            toggleKey(Number(chk.dataset.syncChkRid), chk.dataset.syncChkKey, true);
          });
        };
      }
      const clrAllBtn = $("#btn-sync-clear-all");
      if (clrAllBtn) {
        clrAllBtn.onclick = () => {
          reportEl.querySelectorAll(".sync-cand-check").forEach((chk) => {
            chk.checked = false;
            toggleKey(Number(chk.dataset.syncChkRid), chk.dataset.syncChkKey, false);
          });
        };
      }

      const confirmBtn = $("#btn-sync-confirm-selected");
      if (confirmBtn) {
        confirmBtn.onclick = async () => {
          const totalSel = countSelectedSyncKeys();
          if (totalSel === 0) return;
          const selectedMap = {};
          for (const [rid, s] of state.syncSelectedKeys.entries()) {
            if (s.size > 0) selectedMap[String(rid)] = Array.from(s);
          }
          if (
            !window.confirm(
              `Nạp ${totalSel} ảnh cabin bạn đã xác nhận vào db/residents.db?\n` +
                "App nhận diện C++ sẽ tự động nạp lại sau vài giây."
            )
          ) {
            return;
          }
          await runSyncLinkedCabin(false, selectedMap);
        };
      }

      reportEl.querySelectorAll("[data-sync-trash-tk]").forEach((btn) => {
        btn.onclick = async (ev) => {
          ev.stopPropagation();
          const tk = btn.dataset.syncTrashTk;
          if (!tk) return;
          if (!window.confirm("Chuyển ảnh ứng viên này vào Thùng rác (lần sau sẽ không đề xuất nữa)?")) {
            return;
          }
          btn.disabled = true;
          try {
            await api("/api/photos/trash", {
              method: "POST",
              body: JSON.stringify({ trip_keys: [tk] }),
            });
            toast("Đã chuyển ảnh vào Thùng rác — đang cập nhật lại xem trước...");
            await runSyncLinkedCabin(true);
          } catch (err) {
            btn.disabled = false;
            toast(`Lỗi chuyển Thùng rác: ${err.message}`);
          }
        };
      });
    }
  }

  async function runSyncLinkedCabin(dryRun, selectedKeysByResident = null) {
    if (
      !dryRun &&
      !selectedKeysByResident &&
      !window.confirm(
        "Đồng bộ mẫu góc cabin (có Impostor Guard lọc mẫu gần người lạ & cư dân khác) vào db/residents.db cho tất cả cư dân đã liên kết verified?\n" +
          "App nhận diện C++ sẽ tự động nạp lại sau vài giây."
      )
    ) {
      return;
    }
    try {
      const payload = { dry_run: dryRun, max_per_resident: 6 };
      if (selectedKeysByResident) {
        payload.selected_keys_by_resident = selectedKeysByResident;
      }
      const res = await api("/api/residents/sync-linked-cabin", {
        method: "POST",
        body: JSON.stringify(payload),
      });
      renderSyncReport(res);
      toast(
        dryRun
          ? `Xem trước: ${res.added} ảnh ứng viên cho ${res.residents_processed} cư dân`
          : `Đã nạp ${res.added} mẫu cabin an toàn vào residents.db`
      );
      if (!dryRun) await loadResidentsDetail();
    } catch (err) {
      toast(`Lỗi đồng bộ cabin: ${err.message}`);
    }
  }

  $("#btn-sync-cabin-preview").onclick = () => runSyncLinkedCabin(true);
  $("#btn-toggle-all-residents").onclick = () => {
    const expandable = getExpandableResidentIds();
    if (!expandable.length) return;
    const allExpanded = expandable.every((rid) => state.expandedResidentIds.has(rid));
    const nextExpanded = !allExpanded;
    $$("#residents-list .resident-card").forEach((card) => {
      if (card.querySelector("[data-toggle-rid]")) {
        setResidentCardExpanded(card, nextExpanded);
      }
    });
    updateToggleAllResidentsBtn();
  };
  $("#btn-reload-residents").onclick = loadResidentsDetail;
  $("#btn-reload-suggestions").onclick = loadSuggestions;
  $("#review-include-verified").onchange = loadSuggestions;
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

  // Keep --topbar-h in sync so sticky sub-toolbars (e.g. #gallery-cluster-bar)
  // sit flush directly beneath .topbar on any viewport width.
  (() => {
    const topbar = $(".topbar");
    if (!topbar) return;
    const syncTopbarHeight = () => {
      const h = Math.ceil(topbar.getBoundingClientRect().height);
      if (h > 0) document.documentElement.style.setProperty("--topbar-h", `${h}px`);
    };
    syncTopbarHeight();
    window.addEventListener("resize", syncTopbarHeight);
    if (typeof ResizeObserver !== "undefined") {
      new ResizeObserver(syncTopbarHeight).observe(topbar);
    }
  })();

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
