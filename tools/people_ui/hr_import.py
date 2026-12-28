"""Zero-dependency HR directory spreadsheet (.xlsx / .csv) parser & template builder.

Extracts strictly minimal elevator-operation fields:
    resident_id_code, full_name, site, department, raw_title, role,
    priority_floor, secondary_floor

Sensitive HR PII columns (phone, mobile, email, DOB/birth year, ID card, address)
are intentionally ignored and never persisted.
"""

from __future__ import annotations

import csv
import io
import re
import unicodedata
import xml.etree.ElementTree as ET
import zipfile
from collections import Counter, defaultdict
from typing import Any, Dict, List, Optional, Tuple

from .resident_store import MAX_ROLE_LEN, normalize_role_display

_NS_MAIN = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
_NS_REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"
_NS = {"m": _NS_MAIN, "r": _NS_REL}

VALID_RESIDENT_ID_RE = re.compile(r"^[A-Za-z0-9_-]+$")
VALID_FLOOR_RE = re.compile(r"^[A-Za-z0-9-]{1,6}$")

# Template headers (standard downloadable format for new customer rollouts).
TEMPLATE_HEADERS = [
    "resident_id",
    "name",
    "site",
    "department",
    "role",
    "priority_floor",
    "secondary_floor",
]

TEMPLATE_SAMPLE_ROWS = [
    ["0001", "Nguyen Van A", "Main Building", "Engineering", "Engineer", "6", "1"],
    ["0002", "Tran Thi B", "Main Building", "HR", "Manager", "2", "B"],
]


def _strip_accents(text: str) -> str:
    s = unicodedata.normalize("NFD", str(text or ""))
    s = "".join(ch for ch in s if unicodedata.category(ch) != "Mn")
    return s.replace("đ", "d").replace("Đ", "D")


def _norm_key(text: str) -> str:
    s = _strip_accents(text).lower().strip()
    s = re.sub(r"[^a-z0-9]+", " ", s)
    return re.sub(r"\s+", " ", s).strip()


def normalize_floor_value(raw: Any) -> str:
    """Normalize a floor cell (e.g. 'Tầng 6', 'F6', 'b', '6.0') to 'B' / '6' / ''."""
    s = str(raw or "").strip()
    if not s or s in ("-", "—", "none", "null", "n/a", "na"):
        return ""
    # Strip trailing ".0" from numeric Excel cells.
    if re.fullmatch(r"\d+\.0+", s):
        s = s.split(".", 1)[0]
    norm = _strip_accents(s).strip()
    m = re.fullmatch(r"(?:tang|floor|fl|f)\s*([A-Za-z0-9-]{1,6})", norm, flags=re.IGNORECASE)
    if m:
        s = m.group(1)
    else:
        s = norm
    s = s.strip().upper()
    if not VALID_FLOOR_RE.fullmatch(s):
        return ""
    return s


def normalize_resident_id_code(raw: Any) -> str:
    """Normalize MSNV / Resident ID while preserving leading zeros (e.g. '0001')."""
    s = str(raw or "").strip()
    if not s:
        return ""
    if re.fullmatch(r"\d+\.0+", s):
        s = s.split(".", 1)[0]
    s = re.sub(r"\s+", "", s)
    return s


def resolve_hr_role(
    title_en: str = "",
    title_vi: str = "",
    explicit_role: str = "",
) -> str:
    """Extract dynamic job title from HR spreadsheet without hardcoded role buckets.

    Priority:
      1. Explicit `role` column (standard template)
      2. English job title (`Chức danh tiếng anh`) — kept verbatim
      3. Vietnamese job title (`Chức danh tiếng việt`) fallback
      4. Empty string `""` when absent
    """
    chosen = (
        str(explicit_role or "").strip()
        or str(title_en or "").strip()
        or str(title_vi or "").strip()
    )
    if not chosen:
        return ""
    clean = re.sub(r"[\x00-\x1f\x7f]+", " ", chosen)
    clean = re.sub(r"\s+", " ", clean).strip()
    if len(clean) > MAX_ROLE_LEN:
        clean = clean[:MAX_ROLE_LEN].rstrip()
    return normalize_role_display(clean, default="")


# ---- Header alias matching ------------------------------------------------

_HEADER_ALIASES: Dict[str, Tuple[str, ...]] = {
    "stt": ("stt", "no", "index"),
    "resident_id": (
        "msnv",
        "ma nv",
        "ma nhan vien",
        "ma cu dan",
        "resident id",
        "resident_id",
        "employee id",
        "employee_id",
        "emp id",
        "emp_id",
        "ext id",
        "ext_id",
        "staff id",
        "ma so",
    ),
    "name": (
        "ho ten nhan vien",
        "ho va ten",
        "ho ten",
        "ten nhan vien",
        "full name",
        "fullname",
        "employee name",
        "resident name",
        "name",
        "ten",
    ),
    "title_vi": (
        "chuc danh tieng viet",
        "chuc danh",
        "chuc vu",
        "vi tri",
        "title vi",
        "title_vi",
    ),
    "title_en": (
        "chuc danh tieng anh",
        "english title",
        "job title",
        "title en",
        "title_en",
        "position",
        "title",
    ),
    "role": (
        "role",
        "vai tro",
        "cap bac",
        "nhom quyen",
    ),
    "site": (
        "toa nha",
        "khu vuc",
        "chi nhanh",
        "van phong",
        "co so",
        "site",
        "building",
        "location",
        "branch",
        "office",
    ),
    "department": (
        "phong ban",
        "bo phan",
        "don vi",
        "department",
        "dept",
        "division",
        "team",
    ),
    "priority_floor": (
        "priority floor",
        "priority_floor",
        "tang uu tien",
        "home floor",
        "home_floor",
        "tang chinh",
        "tang",
        "floor",
    ),
    "secondary_floor": (
        "secondary floor",
        "secondary_floor",
        "tang phu",
        "tang 2",
        "floor 2",
    ),
}

_SITE_TEXT_RE = re.compile(
    r"\b(toa nha|van phong|tru so|chi nhanh|vpdd|ha noi|can tho|da nang|building|tower|branch|office)\b"
)


def _match_header_field(cell_text: str) -> Optional[str]:
    norm = _norm_key(cell_text)
    if not norm:
        return None
    for field, aliases in _HEADER_ALIASES.items():
        if norm in aliases:
            return field
    # Secondary substring match for slightly varied header labels
    if "msnv" in norm or "ma nhan vien" in norm or "resident id" in norm or "employee id" in norm:
        return "resident_id"
    if "ho ten" in norm or "ho va ten" in norm:
        return "name"
    if "chuc danh" in norm and "anh" in norm:
        return "title_en"
    if "chuc danh" in norm or "chuc vu" in norm:
        return "title_vi"
    if "priority" in norm and "floor" in norm:
        return "priority_floor"
    if "secondary" in norm and "floor" in norm:
        return "secondary_floor"
    if "tang uu tien" in norm or "tang chinh" in norm:
        return "priority_floor"
    if "tang phu" in norm:
        return "secondary_floor"
    return None


# ---- Pure-stdlib .xlsx & .csv readers -------------------------------------

def _col_ref_to_idx(cell_ref: str) -> int:
    idx = 0
    for ch in cell_ref:
        if ch.isalpha():
            idx = idx * 26 + (ord(ch.upper()) - ord("A") + 1)
        else:
            break
    return idx


def _classify_fill(pattern_el: Optional[ET.Element]) -> str:
    """Classify Excel patternFill as 'none', 'site' (solid strong accent), or 'group'."""
    if pattern_el is None:
        return "none"
    ptype = pattern_el.attrib.get("patternType", "none")
    if ptype != "solid":
        return "none"
    fg = pattern_el.find("m:fgColor", _NS)
    if fg is None:
        return "none"
    rgb = fg.attrib.get("rgb", "").upper()
    theme = fg.attrib.get("theme")
    tint_raw = fg.attrib.get("tint")
    tint = float(tint_raw) if tint_raw is not None else 0.0

    # Ignore white / black / near-white gray background fills.
    if rgb in ("FFFFFFFF", "00FFFFFF", "FF000000", "00000000", "FFF2F2F2", "FFD9D9D9"):
        return "none"
    if theme in ("0", "1"):
        return "none"
    if theme is not None:
        # Solid theme accent with no light tint -> top-level site/building banner.
        if tint <= 0.15:
            return "site"
        return "group"
    if rgb and len(rgb) == 8:
        # Estimate saturation/luminance for explicit ARGB fills.
        r = int(rgb[2:4], 16)
        g = int(rgb[4:6], 16)
        b = int(rgb[6:8], 16)
        if r > 240 and g > 240 and b > 240:
            return "none"
        # Orange/dark accent banners (e.g. #ED7D31) -> site; lighter tints -> group.
        lum = 0.299 * r + 0.587 * g + 0.114 * b
        if lum < 175:
            return "site"
        return "group"
    return "group"


def read_xlsx_sheets(data: bytes) -> List[Dict[str, Any]]:
    """Read all worksheets from an .xlsx binary buffer using Python stdlib only."""
    try:
        zf = zipfile.ZipFile(io.BytesIO(data))
    except zipfile.BadZipFile as exc:
        raise ValueError("invalid_xlsx_file") from exc

    with zf:
        names = set(zf.namelist())
        if "xl/workbook.xml" not in names or "xl/_rels/workbook.xml.rels" not in names:
            raise ValueError("invalid_xlsx_structure")

        # Shared strings
        sst: List[str] = []
        if "xl/sharedStrings.xml" in names:
            sst_root = ET.fromstring(zf.read("xl/sharedStrings.xml"))
            for si in sst_root.findall("m:si", _NS):
                sst.append(
                    "".join(
                        t.text or ""
                        for t in si.iter(f"{{{_NS_MAIN}}}t")
                    )
                )

        # Fill styles for section-banner hierarchy detection
        xf_fill_kinds: List[str] = []
        if "xl/styles.xml" in names:
            styles_root = ET.fromstring(zf.read("xl/styles.xml"))
            fill_kinds: List[str] = []
            for fill in styles_root.findall(".//m:fills/m:fill", _NS):
                fill_kinds.append(_classify_fill(fill.find("m:patternFill", _NS)))
            for xf in styles_root.findall(".//m:cellXfs/m:xf", _NS):
                fid = int(xf.attrib.get("fillId", 0) or 0)
                xf_fill_kinds.append(fill_kinds[fid] if 0 <= fid < len(fill_kinds) else "none")

        wb_xml = ET.fromstring(zf.read("xl/workbook.xml"))
        rels_xml = ET.fromstring(zf.read("xl/_rels/workbook.xml.rels"))
        rel_map = {
            rel.attrib["Id"]: rel.attrib["Target"]
            for rel in rels_xml
            if "Id" in rel.attrib and "Target" in rel.attrib
        }

        sheets: List[Dict[str, Any]] = []
        for sh in wb_xml.findall(".//m:sheets/m:sheet", _NS):
            sname = sh.attrib.get("name", "Sheet")
            rid = sh.attrib.get(f"{{{_NS_REL}}}id", "")
            target = rel_map.get(rid, "")
            if not target:
                continue
            target_path = target.lstrip("/")
            if not target_path.startswith("xl/"):
                target_path = "xl/" + target_path
            if target_path not in names:
                continue

            ws_root = ET.fromstring(zf.read(target_path))
            rows_out: List[Dict[str, Any]] = []
            for row_el in ws_root.findall(".//m:sheetData/m:row", _NS):
                rnum = int(row_el.attrib.get("r", len(rows_out) + 1))
                cells: Dict[int, str] = {}
                fills: Dict[int, str] = {}
                for c_el in row_el.findall("m:c", _NS):
                    ref = c_el.attrib.get("r", "")
                    ci = _col_ref_to_idx(ref) if ref else (len(cells) + 1)
                    ctype = c_el.attrib.get("t", "")
                    s_idx = int(c_el.attrib.get("s", 0) or 0)
                    fills[ci] = xf_fill_kinds[s_idx] if 0 <= s_idx < len(xf_fill_kinds) else "none"

                    val_str = ""
                    if ctype == "inlineStr":
                        is_el = c_el.find("m:is", _NS)
                        if is_el is not None:
                            val_str = "".join(
                                t.text or "" for t in is_el.iter(f"{{{_NS_MAIN}}}t")
                            )
                    else:
                        v_el = c_el.find("m:v", _NS)
                        if v_el is not None and v_el.text is not None:
                            if ctype == "s":
                                idx_s = int(v_el.text)
                                val_str = sst[idx_s] if 0 <= idx_s < len(sst) else ""
                            elif ctype == "b":
                                val_str = "TRUE" if v_el.text == "1" else "FALSE"
                            else:
                                val_str = v_el.text
                    if val_str != "":
                        cells[ci] = val_str
                if cells:
                    rows_out.append({"row_num": rnum, "cells": cells, "fills": fills})
            sheets.append({"name": sname, "rows": rows_out})
        return sheets


def read_csv_sheets(data: bytes) -> List[Dict[str, Any]]:
    """Read a CSV/TSV binary buffer into the same normalized sheet structure."""
    text = ""
    for enc in ("utf-8-sig", "utf-16", "cp1258", "latin-1"):
        try:
            text = data.decode(enc)
            break
        except UnicodeDecodeError:
            continue
    if not text.strip():
        return []

    sample = text[:4096]
    delimiter = ","
    try:
        dialect = csv.Sniffer().sniff(sample, delimiters=",;\t")
        delimiter = dialect.delimiter
    except csv.Error:
        if sample.count(";") > sample.count(","):
            delimiter = ";"
        elif sample.count("\t") > sample.count(","):
            delimiter = "\t"

    reader = csv.reader(io.StringIO(text), delimiter=delimiter)
    rows_out: List[Dict[str, Any]] = []
    for rnum, row in enumerate(reader, start=1):
        cells: Dict[int, str] = {}
        fills: Dict[int, str] = {}
        for ci, val in enumerate(row, start=1):
            v = str(val or "").strip()
            if v != "":
                cells[ci] = v
                fills[ci] = "none"
        if cells:
            rows_out.append({"row_num": rnum, "cells": cells, "fills": fills})
    return [{"name": "CSV", "rows": rows_out}]


# ---- Main HR spreadsheet parser & preview builder -------------------------

def parse_hr_spreadsheet(
    data: bytes,
    filename: str = "",
    *,
    existing_residents_by_ext: Optional[Dict[str, Dict[str, Any]]] = None,
    saved_dept_floors: Optional[Dict[Tuple[str, str], Dict[str, str]]] = None,
    existing_hr_by_code: Optional[Dict[str, Dict[str, Any]]] = None,
) -> Dict[str, Any]:
    """Parse an uploaded .xlsx or .csv file into a structured preview payload.

    Does NOT mutate any database. Only extracts minimal non-PII fields.
    """
    ext = (filename or "").rsplit(".", 1)[-1].lower() if "." in (filename or "") else ""
    is_zip = len(data) >= 4 and data[:4] == b"PK\x03\x04"
    if ext == "xlsx" or (not ext and is_zip):
        sheets = read_xlsx_sheets(data)
    elif ext in ("csv", "tsv", "txt") or not is_zip:
        sheets = read_csv_sheets(data)
    else:
        sheets = read_xlsx_sheets(data)

    if not sheets:
        raise ValueError("empty_spreadsheet")

    res_by_ext = existing_residents_by_ext or {}
    dept_floor_mem = saved_dept_floors or {}
    hr_by_code = existing_hr_by_code or {}

    parsed_records: List[Dict[str, Any]] = []
    warnings: List[Dict[str, Any]] = []
    skipped_sheets: List[Dict[str, Any]] = []
    valid_sheets: List[Dict[str, Any]] = []
    seen_codes: Dict[str, Tuple[str, int]] = {}

    for sh in sheets:
        sname = sh["name"]
        rows = sh["rows"]
        if not rows:
            skipped_sheets.append({"sheet": sname, "reason": "empty_sheet"})
            continue

        # Detect header row within first 10 non-empty rows.
        header_idx: Optional[int] = None
        col_map: Dict[str, int] = {}
        for idx, r in enumerate(rows[:10]):
            cand: Dict[str, int] = {}
            for ci, txt in r["cells"].items():
                field = _match_header_field(txt)
                if field and field not in cand:
                    cand[field] = ci
            if "name" in cand and ("resident_id" in cand or len(cand) >= 2):
                header_idx = idx
                col_map = cand
                break

        if header_idx is None or "name" not in col_map or "resident_id" not in col_map:
            skipped_sheets.append({"sheet": sname, "reason": "missing_hr_columns"})
            continue

        has_site_col = "site" in col_map
        has_dept_col = "department" in col_map
        has_floor_col = "priority_floor" in col_map
        has_sec_floor_col = "secondary_floor" in col_map

        cur_site = sname
        cur_dept = ""
        sheet_count = 0
        sheet_sites: Counter[str] = Counter()

        for r in rows[header_idx + 1 :]:
            cells = r["cells"]
            fills = r["fills"]
            rnum = r["row_num"]

            raw_id = cells.get(col_map["resident_id"], "").strip()
            raw_name = cells.get(col_map["name"], "").strip()
            raw_stt = cells.get(col_map["stt"], "").strip() if "stt" in col_map else ""

            # Hierarchical banner/section row (only col 1 / first cell populated, no ID & no name).
            if not raw_id and not raw_name:
                banner_ci = min(cells.keys())
                banner_txt = cells.get(banner_ci, "").strip()
                if not banner_txt or banner_txt.isdigit():
                    continue
                fill_kind = fills.get(banner_ci, "none")
                norm_banner = _norm_key(banner_txt)
                is_site_banner = (fill_kind == "site") or bool(_SITE_TEXT_RE.search(norm_banner))
                if is_site_banner:
                    cur_site = banner_txt
                    cur_dept = ""
                else:
                    cur_dept = banner_txt
                continue

            # Missing MSNV or missing Name -> warning, skip cleanly.
            if not raw_id:
                warnings.append(
                    {
                        "sheet": sname,
                        "row": rnum,
                        "code": "missing_resident_id",
                        "detail": raw_name,
                    }
                )
                continue
            if not raw_name:
                warnings.append(
                    {
                        "sheet": sname,
                        "row": rnum,
                        "code": "missing_name",
                        "detail": raw_id,
                    }
                )
                continue

            code = normalize_resident_id_code(raw_id)
            if not VALID_RESIDENT_ID_RE.fullmatch(code):
                warnings.append(
                    {
                        "sheet": sname,
                        "row": rnum,
                        "code": "invalid_resident_id",
                        "detail": raw_id,
                    }
                )
                continue

            if code in seen_codes:
                prev_sh, prev_row = seen_codes[code]
                warnings.append(
                    {
                        "sheet": sname,
                        "row": rnum,
                        "code": "duplicate_resident_id",
                        "detail": f"{code} (trùng {prev_sh} dòng {prev_row})",
                    }
                )
                continue
            seen_codes[code] = (sname, rnum)

            site = (
                cells.get(col_map["site"], "").strip()
                if has_site_col
                else cur_site
            ) or sname
            dept = (
                cells.get(col_map["department"], "").strip()
                if has_dept_col
                else cur_dept
            )
            title_en = cells.get(col_map["title_en"], "").strip() if "title_en" in col_map else ""
            title_vi = cells.get(col_map["title_vi"], "").strip() if "title_vi" in col_map else ""
            explicit_role = cells.get(col_map["role"], "").strip() if "role" in col_map else ""
            role = resolve_hr_role(title_en, title_vi, explicit_role)
            raw_title = title_vi if (title_vi and title_vi.lower() != role.lower()) else ""

            pfloor = (
                normalize_floor_value(cells.get(col_map["priority_floor"], ""))
                if has_floor_col
                else ""
            )
            sfloor = (
                normalize_floor_value(cells.get(col_map["secondary_floor"], ""))
                if has_sec_floor_col
                else ""
            )
            if sfloor and pfloor and sfloor.lower() == pfloor.lower():
                sfloor = ""

            parsed_records.append(
                {
                    "resident_id_code": code,
                    "full_name": raw_name,
                    "site": site,
                    "department": dept,
                    "raw_title": raw_title,
                    "role": role,
                    "priority_floor": pfloor,
                    "secondary_floor": sfloor,
                    "source_sheet": sname,
                    "row_num": rnum,
                    "has_explicit_floor": bool(pfloor),
                }
            )
            sheet_count += 1
            sheet_sites[site] += 1

        valid_sheets.append(
            {
                "sheet": sname,
                "row_count": sheet_count,
                "has_floor_column": has_floor_col,
                "sites": [
                    {"site": k, "count": v}
                    for k, v in sorted(sheet_sites.items(), key=lambda kv: (-kv[1], kv[0]))
                ],
            }
        )

    if not parsed_records and not warnings:
        raise ValueError("no_hr_rows_found")

    # Infer suggested default floors per (site, department):
    # Priority: 1) saved hr_dept_floors -> 2) majority floor of existing residents.db in that dept
    #           -> 3) majority explicit floor inside the uploaded file itself.
    dept_counts: Counter[Tuple[str, str]] = Counter()
    dept_res_pfloors: Dict[Tuple[str, str], Counter[str]] = defaultdict(Counter)
    dept_res_sfloors: Dict[Tuple[str, str], Counter[str]] = defaultdict(Counter)
    dept_file_pfloors: Dict[Tuple[str, str], Counter[str]] = defaultdict(Counter)
    dept_file_sfloors: Dict[Tuple[str, str], Counter[str]] = defaultdict(Counter)
    sites_summary: Counter[Tuple[str, str]] = Counter()

    for rec in parsed_records:
        key = (rec["site"], rec["department"])
        dept_counts[key] += 1
        sites_summary[(rec["source_sheet"], rec["site"])] += 1
        if rec["priority_floor"]:
            dept_file_pfloors[key][rec["priority_floor"]] += 1
        if rec["secondary_floor"]:
            dept_file_sfloors[key][rec["secondary_floor"]] += 1
        rinfo = res_by_ext.get(rec["resident_id_code"])
        if rinfo:
            hf = normalize_floor_value(rinfo.get("home_floor_label", ""))
            sf = normalize_floor_value(rinfo.get("secondary_floor_label", ""))
            if hf:
                dept_res_pfloors[key][hf] += 1
            if sf:
                dept_res_sfloors[key][sf] += 1

    departments_out: List[Dict[str, Any]] = []
    for (site, dept), cnt in sorted(
        dept_counts.items(), key=lambda kv: (kv[0][0], -kv[1], kv[0][1])
    ):
        saved = dept_floor_mem.get((site, dept)) or {}
        sug_p = str(saved.get("priority_floor") or "")
        sug_s = str(saved.get("secondary_floor") or "")
        sug_src = "saved" if sug_p else ""

        if not sug_p and dept_file_pfloors[(site, dept)]:
            sug_p = dept_file_pfloors[(site, dept)].most_common(1)[0][0]
            sug_src = "file"
        if not sug_p and dept_res_pfloors[(site, dept)]:
            sug_p = dept_res_pfloors[(site, dept)].most_common(1)[0][0]
            sug_src = "residents"

        if not sug_s and dept_file_sfloors[(site, dept)]:
            cand_s = dept_file_sfloors[(site, dept)].most_common(1)[0][0]
            if cand_s != sug_p:
                sug_s = cand_s
        if not sug_s and dept_res_sfloors[(site, dept)]:
            cand_s = dept_res_sfloors[(site, dept)].most_common(1)[0][0]
            if cand_s != sug_p:
                sug_s = cand_s

        departments_out.append(
            {
                "site": site,
                "department": dept,
                "count": cnt,
                "suggested_priority_floor": sug_p,
                "suggested_secondary_floor": sug_s,
                "suggestion_source": sug_src,
                "matched_residents": sum(dept_res_pfloors[(site, dept)].values()),
            }
        )

    # Compute diff preview counts against current hr_directory.
    new_count = 0
    update_count = 0
    incoming_codes = set()
    for rec in parsed_records:
        code = rec["resident_id_code"]
        incoming_codes.add(code)
        rec["exists_in_hr"] = code in hr_by_code
        rec["exists_in_residents"] = code in res_by_ext
        if code in hr_by_code:
            update_count += 1
        else:
            new_count += 1

    missing_active_count = sum(
        1
        for code, row in hr_by_code.items()
        if int(row.get("active", 1)) == 1 and code not in incoming_codes
    )

    sites_out = [
        {"sheet": sh, "site": st, "count": cnt}
        for (sh, st), cnt in sorted(sites_summary.items(), key=lambda kv: (-kv[1], kv[0][0], kv[0][1]))
    ]

    distinct_roles = sorted(
        {r["role"] for r in parsed_records if r.get("role")},
        key=lambda x: x.lower(),
    )

    return {
        "filename": filename,
        "valid_sheets": valid_sheets,
        "skipped_sheets": skipped_sheets,
        "sites": sites_out,
        "departments": departments_out,
        "records": parsed_records,
        "warnings": warnings,
        "summary": {
            "total_parsed": len(parsed_records),
            "new_count": new_count,
            "update_count": update_count,
            "missing_active_count": missing_active_count,
            "warnings_count": len(warnings),
            "matched_residents_count": sum(1 for r in parsed_records if r["exists_in_residents"]),
            "distinct_roles_count": len(distinct_roles),
        },
        "roles": distinct_roles,
    }


# ---- Standard template builders (.csv and .xlsx) --------------------------

def build_hr_template_csv() -> bytes:
    """Return a UTF-8 BOM CSV template compatible with Excel and our importer."""
    buf = io.StringIO()
    writer = csv.writer(buf)
    writer.writerow(TEMPLATE_HEADERS)
    for row in TEMPLATE_SAMPLE_ROWS:
        writer.writerow(row)
    return ("\ufeff" + buf.getvalue()).encode("utf-8")


def _xml_escape(s: str) -> str:
    return (
        str(s)
        .replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace('"', "&quot;")
    )


def _col_idx_to_letters(idx: int) -> str:
    out = []
    n = idx
    while n > 0:
        n, rem = divmod(n - 1, 26)
        out.append(chr(ord("A") + rem))
    return "".join(reversed(out))


def build_hr_template_xlsx() -> bytes:
    """Build a minimal valid OOXML .xlsx template using Python stdlib only."""
    all_rows = [TEMPLATE_HEADERS] + TEMPLATE_SAMPLE_ROWS
    row_xml_parts: List[str] = []
    for r_idx, row in enumerate(all_rows, start=1):
        cells_xml: List[str] = []
        for c_idx, val in enumerate(row, start=1):
            ref = f"{_col_idx_to_letters(c_idx)}{r_idx}"
            style_attr = ' s="1"' if r_idx == 1 else ""
            cells_xml.append(
                f'<c r="{ref}" t="inlineStr"{style_attr}><is><t>{_xml_escape(val)}</t></is></c>'
            )
        row_xml_parts.append(f'<row r="{r_idx}">{"".join(cells_xml)}</row>')

    sheet_xml = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        f'<worksheet xmlns="{_NS_MAIN}">'
        "<sheetData>"
        + "".join(row_xml_parts)
        + "</sheetData></worksheet>"
    )

    content_types = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
        '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
        '<Default Extension="xml" ContentType="application/xml"/>'
        '<Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/>'
        '<Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/>'
        '<Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/>'
        "</Types>"
    )
    root_rels = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
        '<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/>'
        "</Relationships>"
    )
    workbook_xml = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        f'<workbook xmlns="{_NS_MAIN}" xmlns:r="{_NS_REL}">'
        '<sheets><sheet name="HR_Directory" sheetId="1" r:id="rId1"/></sheets>'
        "</workbook>"
    )
    workbook_rels = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
        '<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/>'
        '<Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/>'
        "</Relationships>"
    )
    styles_xml = (
        '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
        f'<styleSheet xmlns="{_NS_MAIN}">'
        '<fonts count="2">'
        '<font><sz val="11"/><name val="Calibri"/></font>'
        '<font><b/><sz val="11"/><color rgb="FFFFFFFF"/><name val="Calibri"/></font>'
        "</fonts>"
        '<fills count="3">'
        '<fill><patternFill patternType="none"/></fill>'
        '<fill><patternFill patternType="gray125"/></fill>'
        '<fill><patternFill patternType="solid"><fgColor rgb="FF1F4E78"/></patternFill></fill>'
        "</fills>"
        '<borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>'
        '<cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>'
        '<cellXfs count="2">'
        '<xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/>'
        '<xf numFmtId="0" fontId="1" fillId="2" borderId="0" xfId="0" applyFont="1" applyFill="1"/>'
        "</cellXfs>"
        "</styleSheet>"
    )

    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("[Content_Types].xml", content_types)
        zf.writestr("_rels/.rels", root_rels)
        zf.writestr("xl/workbook.xml", workbook_xml)
        zf.writestr("xl/_rels/workbook.xml.rels", workbook_rels)
        zf.writestr("xl/styles.xml", styles_xml)
        zf.writestr("xl/worksheets/sheet1.xml", sheet_xml)
    return out.getvalue()
