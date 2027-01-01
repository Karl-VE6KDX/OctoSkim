// ---------- status page ----------
async function iqRecord(i) {
  const r = await post("/api/iq/record", new URLSearchParams({ stream: i, seconds: 60 }).toString());
  if (!r.ok) toast(r.error || "Could not start the recording"); else toast("Recording 60 s of IQ");
  pollStatus();
}
function dur(s) {
  if (s == null || s < 0) return "";
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
  return (d ? d + "d " : "") + (d || h ? h + "h " : "") + m + "m";
}
// The Web-888's GPS (0.39.1): satellites and fixes from its /status page, clock and grid from its GPS figures, and the
// position typed in on its admin page.
function kiwiGpsRows(k) {
  const warn = t => `<span style="color:var(--warn)">${t}</span>`;
  const grid = k.gps_grid || (k.lat != null ? latLonToGrid(k.lat, k.lon) : "");
  const mine = (typeof cfg !== "undefined" && cfg && cfg.grid) || "";
  const differs = grid && mine && grid.slice(0, 4).toUpperCase() !== mine.slice(0, 4).toUpperCase();
  return kvList([
    ["Satellites", k.gps_good > 0 ? `${k.gps_good} in use${k.gps_track ? ` of ${k.gps_track} tracked` : ""}` : warn("none")],
    ["Fixes", `${k.fixes_min || 0} a minute`],
    ["ADC clock", k.gps_clk ? `${(+k.gps_clk).toFixed(6)} MHz` : ""],
    ["GPS corrections", k.gps_corr != null ? `<span title="How often the GPS has corrected the receiver's ADC clock (the red figure on its GPS page)">${k.gps_corr}</span>` : ""],
    ["Grid", grid ? esc(grid) + (differs ? " " + warn(`(OctoSkim uses ${esc(mine)}; set the Web-888's location under Admin > Public)`) : "") : ""],
    ["Position (set on the Web-888)", k.lat != null ? `<span title="Not the GPS fix: the location typed in on the Web-888's admin page under Public (or, if never set, its guess from your internet address). Change it there.">${(+k.lat).toFixed(4)}, ${(+k.lon).toFixed(4)}</span>` : ""],
    ["Altitude", k.lat != null && k.asl ? `${k.asl} m` : ""],
  ]);
}

function kvList(rows) {
  const r = rows.filter(([, v]) => v !== undefined && v !== null && v !== "");
  return r.length ? `<dl class="kv">${r.map(([k, v]) => `<dt>${esc(k)}</dt><dd>${v}</dd>`).join("")}</dl>` : `<div class="sub">Not reported.</div>`;
}
function meterRow(m) {
  const u = (m.unit || "").toLowerCase();
  const has = m.value !== undefined;
  let txt = has ? m.value.toFixed(u.startsWith("deg") || u === "volts" || u === "amps" ? 1 : 0) : "–";
  let unit = { degc: "°C", degf: "°F", volts: "V", amps: "A", rpm: "rpm", dbm: "dBm", dbfs: "dBFS", swr: ":1", watts: "W" }[u] || m.unit;
  if (has && u === "degc") txt += "°C / " + (m.value * 9 / 5 + 32).toFixed(0) + "°F", unit = "";
  const span = m.hi - m.low;
  const pct = has && span > 0 ? Math.max(0, Math.min(100, (m.value - m.low) / span * 100)) : 0;
  const cls = u.startsWith("deg") ? (pct > 70 ? "bad" : pct > 55 ? "warn" : "") : "";
  const name = { PATEMP: "PA temperature", "+13.8A": "Supply (before fuse)", "+13.8B": "Supply (after fuse)", MAINFAN: "Main fan", PAFAN: "PA fan" }[m.nam] || m.nam;
  return `<div class="meter" title="${esc(m.desc || "")}"><span>${esc(name)}</span><div class="bar"><i class="${cls}" style="width:${pct}%"></i></div><b>${has ? esc(txt + (unit ? " " + unit : "")) : "–"}</b></div>`;
}
function sUnits(dbm) {
  if (dbm == null) return "";
  if (dbm > -73) return "S9+" + Math.round(dbm + 73);
  return "S" + Math.max(0, Math.min(9, Math.round(9 + (dbm + 73) / 6)));
}

async function pollStatus() {
  let st;
  try { st = await (await fetch("/api/status")).json(); } catch (e) { return; }
  try { spData = await (await fetch("/api/spots?" + spotQuery())).json(); } catch (e) { }
  const r = st.radio || {}, info = r.info || {}, ver = r.version || {}, rad = r.radio || {}, gps = r.gps || {}, il = r.interlock || {}, h = st.host || {};
  const meters = r.meters || [];
  const health = meters.filter(m => (m.src === "RAD" || m.src === "TX-" || m.src === "AMP") && /^(deg|temp|volts|amps|rpm)/i.test(m.unit || ""));
  const radioCard = state && state.radio_version === "Web-888" ? `<div class="card scard"><h4>Radio</h4><p class="sub">No Flex in use: OctoSkim is skimming the Web-888 on its own. Its channels, GPS and settings are on the <a href="#kiwi" data-go="kiwi">Web-888</a> page.</p></div>` : `<div class="card scard"><h4>Radio</h4>${kvList([
    ["Model", esc(info.model || state?.radio_model || "")],
    ["Name", esc(rad.nickname || info.name || "")],
    ["Callsign", esc(rad.callsign || info.callsign || "")],
    ["Serial", esc(info.chassis_serial || "")],
    ["Firmware", esc(info.software_ver || ver["SmartSDR-MB"] || "")],
    ["Up for", r.uptime != null ? dur(r.uptime) : ""],
    ["Address", esc([info.ip, info.mac].filter(Boolean).join(" · "))],
    ["Receivers", info.scu ? `${esc(info.scu)} SCU · ${esc(info.slice || "")} slices` : ""],
    ["Slices available", rad.slices != null ? esc(rad.slices) : ""],
    ["Pans available", rad.panadapters != null ? esc(rad.panadapters) : ""],
    ["Region", esc(rad.region || info.region || "")],
    ["Reference", esc(rad["oscillator.state"] || rad["oscillator.setting"] || "")],
    ["Transmitter", esc([il.state, il.reason].filter(Boolean).join(" · "))],
  ])}</div>`;
  // Radio load: the 6700 reports no CPU/DSP load, so judge it by what it does report: slices and pans in use, and
  // whether it still sends all the audio (an overworked radio quietly sends fewer DAX packets).
  let loadRow = "";
  const sTot = +(info.slice || state?.max_slices || 0);
  if (sTot && rad.slices != null) {
    const sUsed = Math.max(0, sTot - +rad.slices), pUsed = rad.panadapters != null ? Math.max(0, sTot - +rad.panadapters) : null;
    const worst = st.worst_audio_pct_hour;
    let word, col;
    // Measured on VE6KDX's 6700 (13-Dec): when overloaded it drops 85 ms blocks on every slice about twice a second.
    // That wrecks WSPR (2-minute signals: 83-85% audio gave ~0.2 decodes a slot against 25-30 at 99.8%); FT8/FT4 cope.
    if (worst != null && worst < 70) { word = "overloaded: WSPR slots get skipped"; col = "var(--bad)"; }
    else if (worst != null && worst < 98) { word = "at its limit: WSPR loses decodes (FT8/FT4 cope)"; col = "var(--warn)"; }
    else if (sUsed * 2 < sTot && (pUsed == null || pUsed * 2 < sTot)) { word = "light"; col = "var(--ok)"; }
    else { word = "busy, keeping up"; col = "var(--ok)"; }
    const parts = [`${sUsed} of ${sTot} slices`];
    if (pUsed != null) parts.push(`${pUsed} of ${sTot} pans`);
    parts.push(worst != null ? `worst audio ${st.worst_audio_minutes >= 60 ? "last hour" : "last " + st.worst_audio_minutes + " min"} ${(+worst).toFixed(1)}%` : "audio: measuring...");
    loadRow = `<div class="loadrow" title="The radio does not report its own CPU load. This is worked out from what it does report: slices and panadapters in use, and whether it still sends all the audio. An overworked radio quietly sends fewer audio packets."><span>Radio load</span><div><b style="color:${col}">${word}</b><div class="sub">${parts.join(" · ")}</div></div></div>`;
  }
  const noFlex = state && state.radio_version === "Web-888"; // just the Web-888 (0.39.1): no Flex cards
  const healthCard = noFlex ? "" : `<div class="card scard"><h4>Radio health</h4>${loadRow}${health.length ? health.map(meterRow).join("") : `<div class="sub">Waiting for the radio's meters...</div>`}</div>`;
  const gpsStatus = gps.status || info.gps || "";
  const gpsPresent = gpsStatus && !/not present/i.test(gpsStatus);
  const kg = st.kiwi && st.kiwi.gps_good != null ? st.kiwi : null;
  const flexRows = gpsPresent ? kvList([
    ["Status", esc(gps.status || info.gps || "")],
    ["Grid", esc(gps.grid || "")],
    ["Position", gps.lat ? esc(`${gps.lat}, ${gps.lon}`) : ""],
    ["Altitude", esc(gps.altitude || "")],
    ["Satellites", gps.tracked ? esc(`${gps.tracked} tracked / ${gps.visible} visible`) : ""],
    ["Freq. error", esc(gps.freq_error || "")],
    ["GPS time", esc(gps.time || "")],
  ]) : "";
  const gpsCard = noFlex ? (kg ? `<div class="card scard"><h4>GPS (Web-888)</h4>${kiwiGpsRows(kg)}</div>` : "")
    : gpsPresent ? `<div class="card scard"><h4>GPS</h4>${flexRows}${kg ? `<div class="sub" style="margin-top:6px"><b>Web-888</b></div>${kiwiGpsRows(kg)}` : ""}</div>`
    : kg ? `<div class="card scard"><h4>GPS (Web-888)</h4><div class="sub">The Flex has no GPS fitted.</div>${kiwiGpsRows(kg)}</div>`
    : `<div class="card scard"><h4>GPS</h4><div class="sub">No GPS fitted${gpsStatus ? "" : " (not reported)"}.</div></div>`;
  const levels = {};
  for (const m of meters) if (m.src === "SLC" && m.nam === "LEVEL" && m.value !== undefined) levels[m.num] = m.value;
  const audio = st.audio || [];
  const audioCard = `<div class="card scard" style="grid-column: 1 / -1"><h4>${noFlex ? "Web-888 channels for WSPR and FST4" : "OctoSkim's slices"}</h4>${audio.length ? `<div class="tscroll"><table><thead><tr><th>Slice</th><th>Band</th><th>Mode</th><th>Dial MHz</th><th>Antenna</th><th>DAX</th><th title="Everything the radio hears in the 1300-1700 Hz filter (mostly the band noise), in dBm and S-units: S9 = -73 dBm, 6 dB per S-unit">Level in filter (noise)</th><th>Audio last minute</th><th>Lost on the way</th></tr></thead><tbody>${audio.map(a => {
    const lvl = levels[a.slice];
    const pct = a.per_min >= 0 ? a.per_min / a.expected_per_min * 100 : null;
    return `<tr><td><b>${a.src ? esc(a.src) : esc(a.letter)}</b>${a.src ? "" : hopBadge(a.dial_mhz)}</td><td>${esc(bandOf(a.dial_mhz))}</td><td>${esc(a.mode || modeOfFreq(a.dial_mhz))}</td><td>${a.dial_mhz.toFixed(4)}</td><td>${esc((a.ant || "–").replace("_", " "))}${a.tx ? ' <span class="sub" title="This slice is the transmit slice">TX</span>' : ""}</td><td>${a.dax || "–"}</td>
      <td>${lvl !== undefined ? `${lvl.toFixed(0)} dBm (${sUnits(lvl)})` : "–"}</td>
      <td style="color:${pct == null ? "inherit" : pct >= 97 ? "var(--ok)" : pct >= 85 ? "var(--warn)" : "var(--bad)"}">${pct == null ? "measuring..." : pct.toFixed(0) + "% (" + a.per_min + " packets)"}</td>
      <td>${a.lost_per_min >= 0 ? a.lost_per_min : "–"}</td></tr>`;
  }).join("")}</tbody></table></div>` : `<div class="sub">Not running.</div>`}</div>`;
  // Clock check from the decodes: other stations' clocks vary, but their median DT sits near 0 s when ours is right.
  const nowS = Date.now() / 1000 + skew;
  const dts = decodes.filter(d => d.slot >= nowS - 3600 && typeof d.dt === "number").map(d => d.dt).sort((a, b) => a - b);
  let clockCheck = "";
  if (dts.length >= 5) {
    const med = dts[Math.floor(dts.length / 2)];
    const col = Math.abs(med) <= 0.5 ? "var(--ok)" : Math.abs(med) <= 1.0 ? "var(--warn)" : "var(--bad)";
    const word = Math.abs(med) <= 0.5 ? "good" : Math.abs(med) <= 1.0 ? "a little off" : "off: check the PC clock";
    clockCheck = `<span style="color:${col}">${word}</span><div class="sub">median DT ${med >= 0 ? "+" : ""}${med.toFixed(1)} s, ${dts.length} decodes in the last hour</div>`;
  } else clockCheck = `<span class="sub">needs a few decodes first</span>`;
  const memUsed = h.mem_total_mb ? Math.round((h.mem_total_mb - h.mem_avail_mb) / h.mem_total_mb * 100) : null;
  // Fixed-width numbers and fixed table columns, so nothing moves when a figure changes.
  const pctBar = (p, cls) => p == null ? "" : `<div class="bar"><i class="${cls || ""}" style="width:${Math.max(0, Math.min(100, p))}%"></i></div>`;
  const memPct = memUsed;
  const fsMemPct = h.proc_mem_mb != null && h.mem_total_mb ? h.proc_mem_mb / h.mem_total_mb * 100 : null;
  const res = `<table class="res"><colgroup><col style="width:22%"><col style="width:39%"><col style="width:39%"></colgroup>
    <thead><tr><th></th><th>Whole PC</th><th>OctoSkim</th></tr></thead><tbody>
    <tr><td class="lbl">CPU</td>
      <td>${h.cpu_pct != null ? pctBar(h.cpu_pct) + `<span class="num">${(+h.cpu_pct).toFixed(1)} %</span>` : h.load1 != null ? `<span class="num">load ${h.load1}</span>` : "–"}</td>
      <td>${h.proc_cpu_pct != null ? pctBar(h.proc_cpu_pct) + `<span class="num">${(+h.proc_cpu_pct).toFixed(1)} %</span>` : "–"}</td></tr>
    <tr><td class="lbl">Memory</td>
      <td>${memPct != null ? pctBar(memPct) + `<span class="num">${memPct} % of ${(h.mem_total_mb / 1024).toFixed(1)} GB</span>` : "–"}</td>
      <td>${h.proc_mem_mb != null ? pctBar(fsMemPct) + `<span class="num">${h.proc_mem_mb} MB</span>` : "–"}</td></tr>
    </tbody></table>`;
  const pcCard = `<div class="card scard"><h4>This PC</h4>${kvList([
    ["Computer", esc(h.hostname || "")],
    ["OctoSkim", "v" + esc(st.version)],
    ["Up for", dur(h.uptime)],
    ["CPU temp", h.cpu_temp_c != null ? `${h.cpu_temp_c.toFixed(0)}°C` : ""],
  ])}${res}</div>`;
  const timeCard = `<div class="card scard"><h4>Time</h4>${kvList([
    ["Clock check", clockCheck],
    ["Radio clock", noFlex ? "" : st.radio_clock_offset_s == null ? (st.audio && st.audio.length ? "not used (audio timed by this PC)" : "") : Math.abs(st.radio_clock_offset_s) < 0.2 ? "agrees with this PC" : Math.abs(st.radio_clock_offset_s) > 86400 ? `not set (${(Math.abs(st.radio_clock_offset_s) / 86400).toFixed(0)} days off)<div class="sub">Harmless: OctoSkim times the audio by this PC's clock and the radio's packet counter</div>` : `${Math.abs(st.radio_clock_offset_s).toFixed(2)} s ${st.radio_clock_offset_s > 0 ? "behind" : "ahead of"} this PC<div class="sub">Time of day from this PC; the radio's timestamps only space the audio</div>`],
    ["PC clock", h.clock_synced == null ? "" : h.clock_synced ? `synced (±${h.clock_error_ms} ms)` : `<span style="color:var(--bad)">NOT synced: WSPR needs the clock within 1 s</span>`],
    ["Dropped by PC", !noFlex && h.udp_rcvbuf_errors >= 0 ? `${h.udp_rcvbuf_errors} UDP packets since boot` : ""],
  ])}<h4 style="margin-top:14px">Spot feeds</h4>${kvList((st.feeds || "").split("; ").filter(Boolean).map(x => { const i = x.indexOf(": "); return [esc(x.slice(0, i)), esc(x.slice(i + 2))]; }))}</div>`;
  // CW skimmer: DAX IQ streams.
  const iq = st.iq || [], rec = st.iq_rec || { state: "idle" };
  const recBusy = rec.state === "recording" || rec.state === "saving";
  const iqCard = iq.length ? `<div class="card scard" style="grid-column: 1 / -1"><h4>IQ streams</h4><div class="tscroll"><table><thead><tr><th>Band</th><th title="What OctoSkim decodes from this stream">Modes</th><th>Centre MHz</th><th title="The antenna the radio reports for this stream's panadapter">Antenna</th><th>IQ ch</th><th>Width</th><th title="IQ samples per second arriving, against the rate asked for">IQ arriving</th><th>Packets/s</th><th title="Packets missing according to the radio's packet counter">Lost / min</th><th title="Average power of the whole stream, dB below full scale">Level</th><th></th></tr></thead><tbody>${iq.map((q, i) => {
    const rate = q.rate_class || q.rate_set;
    const pct = q.rate_measured >= 0 && rate ? q.rate_measured / rate * 100 : null;
    const col = pct == null ? "inherit" : pct >= 99 ? "var(--ok)" : pct >= 90 ? "var(--warn)" : "var(--bad)";
    const btn = q.stream && canControl ? `<button class="small" ${recBusy || !q.packets ? "disabled" : ""} onclick="iqRecord(${i})">Record 60 s</button>` : "";
    return `<tr><td><b>${esc(q.band)} m</b></td><td>${esc(q.modes || "–")}</td><td>${q.centre_mhz.toFixed(3)}</td><td${q.ant_radio && q.ant && q.ant_radio !== q.ant ? ` style="color:var(--bad)" title="Should be ${esc(q.ant)}: OctoSkim is moving it"` : ""}>${esc((q.ant_radio || q.ant || "–").replace("_", " "))}</td><td>${q.channel}</td><td>${q.rate_class ? q.rate_class / 1000 + " kHz" : q.stream ? "?" : "–"}</td>
      <td style="color:${col}">${!q.stream ? "–" : pct == null ? "measuring..." : pct.toFixed(1) + "% (" + (q.rate_measured / 1000).toFixed(1) + " k/s)"}</td>
      <td>${q.packets_per_s >= 0 ? q.packets_per_s : "–"}</td><td>${q.lost_per_min >= 0 ? q.lost_per_min : "–"}</td>
      <td>${q.level_dbfs != null ? q.level_dbfs.toFixed(1) + " dBFS" : "–"}</td><td>${btn}</td></tr>${q.note ? `<tr><td></td><td colspan="10" class="sub" style="color:var(--warn)">${esc(q.note)}</td></tr>` : ""}`;
  }).join("")}</tbody></table></div>
  <div class="sub" style="margin-top:8px">${rec.state === "idle" ? "Recordings are IQ WAV files (I left, Q right, 32-bit float, about 1.5 MB per second at 192 kHz), saved next to the settings file. HDSDR and SDR# can play them." :
    rec.state === "recording" ? `Recording ${esc(rec.band)} m: ${rec.done_s.toFixed(0)} of ${rec.seconds} s...` :
    rec.state === "saving" ? "Saving the file..." :
    rec.state === "done" ? `Saved ${esc(rec.band)} m, ${rec.done_s.toFixed(0)} s, ${rec.size_mb} MB${rec.zero_s > 0 ? `, ${rec.zero_s.toFixed(2)} s of it lost packets (filled with silence)` : ""}:<br><code style="user-select:all">${esc(rec.path)}</code>` :
    `<span style="color:var(--bad)">Recording failed: ${esc(rec.error)}</span>`}</div></div>` : "";
  // Four short columns (VE6KDX, 16-Dec): Radio | health + this PC | GPS + time and feeds | spots and log.
  const col = (...c) => `<div class="scol">${c.join("")}</div>`;
  // The operator's own slices OctoSkim leaves alone (0.34.1)
  const ys = (state && state.yours) || [];
  const yoursCard = ys.length ? `<div class="card scard"><h4>${state.mflex === 1 ? "SmartSDR's slices" : "Your slices"}</h4><div class="sub" style="margin-bottom:6px">${state.mflex === 1 ? "On your SmartSDR station. OctoSkim is a separate station (multiFLEX) with letters of its own, and leaves these alone." : "OctoSkim sees these and leaves them alone."}</div>` +
    ys.map(y => `<div class="loadrow yourSl" style="opacity:.75"><span><b>${esc(y.letter)}</b></span><div>${(+y.mhz).toFixed(4)} MHz ${esc(y.mode)}${y.ant ? " · " + esc(y.ant) : ""}${y.dax ? " · DAX audio " + y.dax : ""}${y.tx ? " · TX" : ""}<div class="sub">${y.kept ? "kept for you" : "yours"}</div></div></div>`).join("") + `</div>` : "";
  $("statusCards").innerHTML = radioCard + col(healthCard, pcCard, yoursCard) + col(gpsCard, timeCard) + col(spotsCard(), agCard(st.ag), ampCard()) + audioCard + iqCard + kiwiCard(st.kiwi);
  const groups = Object.entries(r).filter(([k, v]) => v && typeof v === "object" && !Array.isArray(v));
  const brk = k => String(k).replace(/([_.])/g, "$1\u200b"); // lets long names wrap at _ and .
  $("statusRaw").innerHTML = groups.map(([g, o]) => `<div class="card scard raw"><h4>${esc(g)}</h4>${kvList(Object.entries(o).map(([k, v]) => [brk(k), esc(v)]))}</div>`).join("")
    + `<div class="card scard" style="grid-column: 1 / -1"><h4>Meters (${meters.length})</h4><div class="tscroll"><table><thead><tr><th>#</th><th>Source</th><th>Name</th><th>Value</th><th>Unit</th><th>Description</th></tr></thead><tbody>${meters.map(m => `<tr><td>${m.id}</td><td>${esc(m.src)} ${m.num}</td><td>${esc(m.nam)}</td><td>${m.value !== undefined ? m.value : "–"}</td><td>${esc(m.unit)}</td><td>${esc(m.desc)}</td></tr>`).join("")}</tbody></table></div></div>`;
}

// ---------- radios on the network ----------
async function pollDiscovery() {
  let r;
  try { r = await (await fetch("/api/discovery")).json(); } catch (e) { return; }
  const el = $("found");
  if (!dirty && !$("host").value.trim() && r.radios.length === 1) await loadConfig(); // OctoSkim may have filled it in
  const cur = $("host").value.trim();
  if (r.radios.length) {
    el.innerHTML = "Found on your network:" + r.radios.map(x => {
      const name = [x.model, x.callsign, x.nickname && x.nickname !== x.callsign ? `"${x.nickname}"` : ""].filter(Boolean).join(" ");
      const busy = x.inuse_host ? ` · in use by ${esc(x.inuse_host)}` : x.status ? ` · ${esc(x.status)}` : "";
      const btn = x.ip === cur ? `<b style="color:var(--ok)">selected</b>` : `<button type="button" data-ip="${esc(x.ip)}" style="padding:2px 10px">Use this radio</button>`;
      return `<div style="display:flex;gap:10px;align-items:center;margin-top:4px"><span>${esc(name)} at <b>${esc(x.ip)}</b>${busy}</span>${btn}</div>`;
    }).join("");
    el.querySelectorAll("button[data-ip]").forEach(b => b.addEventListener("click", () => { $("host").value = b.dataset.ip; markDirty(); pollDiscovery(); }));
  } else {
    el.textContent = r.listening ? "Looking for radios on your network..." : "Radios on your network are listed here while OctoSkim is stopped.";
  }
}



/// Antenna Genius (0.33.0): one row per AG port, what OctoSkim set on it or why it left it alone.
function agSrc(s) {
  return ({FLEX: "follows the radio", AUTO: "follows its own band data", BCD: "follows BCD band data", P2P: "follows P2P band data", MANUAL: "manual"})[s] || s || "–";
}

/// Amplifier module (0.38.0): which slice carries the band data to the amp, from /api/state.
function ampCard() {
  if (!modOn("amp")) return "";
  const a = (state && state.amp) || {};
  return `<div class="card scard"><h4>Amplifier</h4>${kvList([
    ["Band data", a.mhz > 0 ? esc(bandOf(a.mhz)) : "No TX slice: the radio reports any band"],
    ["Carried by", a.slice ? `slice ${esc(a.slice)} (${(+a.mhz).toFixed(4)} MHz)` : a.mhz > 0 ? `<span style="color:var(--warn)">${esc(a.note || "waiting for the radio")}</span>` : ""],
  ])}<div class="sub" style="margin-top:4px">${cfg && cfg.sched_on ? "Each time slot can pick its own amp band on the Schedule page." : "Set under Settings > Amplifier."}</div></div>`;
}
function agCard(ag) {
  if (!ag || !ag.on) return "";
  const ok = /^connected/.test(ag.state || "");
  const ports = (ag.ports || []).map(p => {
    const now = [p.band && p.band !== "?" && p.band !== "None" ? p.band : "", p.rxant ? "RX " + p.rxant : "", p.txant && p.txant !== p.rxant ? "TX " + p.txant : ""].filter(Boolean).join(" · ");
    const who = p.ours ? `<span style="color:var(--ok)">OctoSkim (${esc(p.input)})</span>` : `<span class="sub" style="margin:0">${esc(agSrc(p.source))}${p.bound ? " · bound to " + esc(p.bound) : ""}</span>`;
    return [`Port ${esc(p.port)}`, `${who}${now ? `<div class="sub" style="margin:2px 0 0">${esc(now)}${p.tx ? " · <b>TX</b>" : ""}</div>` : ""}${p.why ? `<div class="sub" style="margin:2px 0 0">${esc(p.why)}</div>` : ""}`];
  });
  return `<div class="card scard"><h4>Antenna Genius</h4>${kvList([
    ["Link", `<span class="dot ${ok ? "ok" : "warn"}" style="display:inline-block;margin-right:6px"></span>${esc(ag.state || "")}${ag.version ? `<div class="sub" style="margin:2px 0 0">firmware ${esc(ag.version)}</div>` : ""}`],
    ...ports,
  ])}</div>`;
}

/// Settings > Antenna Genius: what the AG reported (ports, bindings, antennas per band). Read-only.
async function pollAgLive() {
  const box = $("agLive");
  if (!box || box.closest("fieldset").classList.contains("hidden")) return;
  let ag;
  try { ag = (await (await fetch("/api/status")).json()).ag; } catch (e) { return; }
  box.innerHTML = agLiveHtml(ag);
}

function agLiveHtml(ag) {
  if (!ag || !ag.on) return `<p class="hint">Tick the box above and Save to connect to the Antenna Genius. Its ports and antennas then show here.</p>`;
  const ok = /^connected/.test(ag.state || "");
  const nm = s => esc(String(s || "").replace(/_/g, " "));
  let h = `<h4 class="agh">Link</h4><div class="aglink"><span class="dot ${ok ? "ok" : "warn"}"></span>${esc(ag.state || "")}${ag.version ? ` · firmware ${esc(ag.version)}` : ""}</div>`;
  if (!ok) return h;
  const ports = ag.ports || [];
  h += `<h4 class="agh">Ports</h4><div class="agports">`;
  for (const p of ports) {
    const bind = p.serial ? `${esc(p.bound)} of ${p.this_radio ? "this radio" : "radio " + esc(p.serial)}` : `not bound${p.input ? ` · OctoSkim uses it for ${esc(p.input)}` : ""}`;
    const who = p.ours ? `<b class="agours">OctoSkim (${esc(p.input)})</b>` : esc(agSrc(p.source));
    const band = p.band && p.band !== "None" ? esc(p.band) : "–";
    h += `<div class="agport"><div class="agpn">Port ${esc(p.port)}</div>${kvList([
      ["Bound to", bind],
      ["In charge", who + (p.tx ? " · <b>transmitting</b>" : "")],
      ["OctoSkim skims", p.bands ? esc(p.bands.replace(/\+/g, ", ")) : "–"],
      ["Band now", band],
      ["RX antenna", nm(p.rxant) || "–"],
      ["TX antenna", nm(p.txant) || "–"],
    ])}${p.why ? `<div class="hint" style="margin-top:6px">${esc(p.why)}</div>` : ""}</div>`;
  }
  h += `</div>`;
  const bands = ag.bands || [], ants = ag.ants || [];
  if (!ants.length) return h;
  // only bands that some antenna covers, in the AG's order
  const used = bands.filter(b => ants.some(a => ((a.rx | a.tx) >> b.id) & 1));
  const on = { rx: {}, tx: {} };
  for (const p of ports) { if (p.rxid) on.rx[p.rxid] = p.port; if (p.txid) on.tx[p.txid] = p.port; }
  const skim = new Set(ports.flatMap(p => (p.bands || "").split("+").filter(Boolean)));
  h += `<h4 class="agh">Antennas</h4><div class="tscroll"><table class="agt"><tr><th>#</th><th>Antenna</th>${used.map(b => `<th class="${skim.has(b.name) ? "agsk" : ""}">${esc(b.name)}</th>`).join("")}<th>In use</th></tr>`;
  for (const a of ants) {
    const r = on.rx[a.id], t = on.tx[a.id];
    const now = r && r === t ? `Port ${r}` : [r ? `RX ${r}` : "", t ? `TX ${t}` : ""].filter(Boolean).join(", ");
    h += `<tr class="${on.rx[a.id] || on.tx[a.id] ? "agon" : ""}"><td>${a.id}</td><td>${nm(a.name)}</td>${used.map(b => {
      const rx = (a.rx >> b.id) & 1, tx = (a.tx >> b.id) & 1;
      return `<td class="${rx || tx ? "agc" : ""}">${rx && tx ? "RX<br>TX" : rx ? "RX" : tx ? "TX" : ""}</td>`;
    }).join("")}<td>${esc(now)}</td></tr>`;
  }
  h += `</table></div><p class="hint">From the Antenna Genius: change antennas and their bands in its own app. Highlighted columns are bands OctoSkim skims now; highlighted rows are antennas a port is using.</p>`;
  return h;
}

// Settings > Antenna Genius: one radio input can only be fed by one port
function agMapGuard(e) {
  const a = $("agA"), b = $("agB");
  if (!a || !b || !a.value || a.value !== b.value) return;
  const other = e && e.target === a ? b : a;
  other.value = other.value === "ANT1" ? "ANT2" : "ANT1";
}
["agA", "agB"].forEach(id => { const el = $(id); if (el) el.addEventListener("change", agMapGuard); });

// ---------- Web-888 / KiwiSDR (0.39.0) ----------
const KBANDS = ["2200", "630", "160", "80", "60", "40", "30", "20", "17", "15", "12", "10", "6"];
// F = FST4W, S = FST4: 630 and 2200 m only, from the same channel as WSPR (0.39.1)
const KMODES = [["W", "WSPR", "wspr"], ["F", "FST4W", "fst4"], ["S", "FST4", "fst4"], ["8", "FT8", "ft8"], ["4", "FT4", "ft8"], ["C", "CW", "cw"], ["R", "RTTY", "rtty"]];
const kiwiHas = (b, m) => "FS".includes(m) ? ["2200", "630"].includes(b) : !((m === "8" && ["2200", "630"].includes(b)) || (m === "4" && ["2200", "630", "160", "60"].includes(b)));
let kiwiPassClear = false;
function kiwiLoad() {
  if (!$("kiwiMx")) return;
  $("kiwi_host").value = cfg.kiwi_host || "";
  $("kiwi_pass").value = ""; kiwiPassClear = false;
  $("kiwi_pass").placeholder = cfg.kiwi_pass_set ? "set (type to change)" : "none";
  $("kiwiPassClear").classList.toggle("hidden", !cfg.kiwi_pass_set);
  $("kiwi_only").value = cfg.kiwi_only ? "1" : "0";
  $("kiwi_skip").checked = !!cfg.kiwi_skip;
  $("kiwi_fcal").value = cfg.kiwi_nocal ? "off" : cfg.flex_cal_auto ? "keep" : "show";
  const on = {};
  (cfg.kiwi_ch || "").split(",").filter(Boolean).forEach(t => { const [b0, m] = t.split(":"), b = b0.replace(/m$/i, ""); on[b] = (on[b] || "") + (m || "W").toUpperCase(); });
  $("kiwiMx").innerHTML = `<tr><th></th>${KBANDS.map(b => `<th>${b}</th>`).join("")}</tr>` + KMODES.map(([m, name, mod]) =>
    `<tr data-kmod="${mod}"><td class="l">${name}</td>${KBANDS.map(b => kiwiHas(b, m)
      ? `<td><input type="checkbox" data-kb="${b}" data-km="${m}"${(on[b] || "").includes(m) ? " checked" : ""} aria-label="${name} ${b} m"></td>` : "<td></td>").join("")}</tr>`).join("");
  $("kiwiMx").querySelectorAll("input").forEach(i => i.addEventListener("change", () => { kiwiCount(); markDirty(); }));
  kiwiModRows(); // (the Flex / Web-888 choice follows kiwi_only in applyModules, after the modules load)
}
/// A first set of bands when the Web-888 is new: WSPR on 40, 30 and 20 m, FT8 on 20 m too (just a Web-888), or
/// bands the Flex isn't on (next to the Flex: 2200 and 630 m WSPR, often on another antenna). Edited on its page.
function kiwiDefaultBands(rig) {
  const want = rig === "kiwi" ? { "40": "W", "30": "W", "20": "W8" } : { "630": "W", "2200": "W" };
  $("kiwiMx").querySelectorAll("input").forEach(i => { i.checked = (want[i.dataset.kb] || "").includes(i.dataset.km); });
  kiwiCount();
}
// Rows of switched-off modules are hidden; their ticks are kept (the server leaves those modes out anyway).
function kiwiModRows() {
  if ($("kiwiMx")) $("kiwiMx").querySelectorAll("tr[data-kmod]").forEach(r => r.classList.toggle("hidden", !modOn(r.dataset.kmod)));
  if ($("kiwiCount")) kiwiCount();
}
function kiwiChText() {
  if (!$("kiwiMx")) return cfg.kiwi_ch || "";
  const by = {};
  $("kiwiMx").querySelectorAll("input:checked").forEach(i => { by[i.dataset.kb] = (by[i.dataset.kb] || "") + i.dataset.km; });
  return KBANDS.filter(b => by[b]).map(b => b + ":" + by[b]).join(",");
}
let kiwiRx = null; // the receiver's own figures (channels, in use, GPS) from the last /api/status
function kiwiCount() {
  const t = kiwiChText(), n = t ? t.split(",").length : 0, all = kiwiRx && kiwiRx.rx_chans || 12;
  $("kiwiCount").textContent = n ? `${n} band${n === 1 ? "" : "s"}: at least ${n} of the ${all} channels (more where a band's modes don't fit one channel)` : "No bands ticked";
}
if ($("kiwiPassClear")) $("kiwiPassClear").addEventListener("click", () => { kiwiPassClear = true; $("kiwi_pass").value = ""; $("kiwi_pass").placeholder = "none (Save to remove)"; $("kiwiPassClear").classList.add("hidden"); markDirty(); });

function kiwiRows(k) {
  return (k.channels || []).map(c => {
    const pct = c.rate && c.rate_measured > 0 ? c.rate_measured / c.rate * 100 : null;
    const col = c.state !== "running" ? "var(--warn)" : pct == null ? "inherit" : pct >= 98 ? "var(--ok)" : pct >= 90 ? "var(--warn)" : "var(--bad)";
    const st = c.state === "running" ? (pct == null ? "measuring..." : pct.toFixed(1) + "%") : esc(c.state);
    const note = c.note || (c.left_out ? "doesn't fit this channel: " + c.left_out : "");
    return `<tr><td><b>${esc(c.band)} m</b></td><td>${esc(c.modes || "–")}</td><td>${c.centre_mhz ? c.centre_mhz.toFixed(3) : "–"}</td><td>${c.rate ? c.rate / 1000 + " kHz" : "–"}</td>
      <td style="color:${col}">${st}</td><td>${c.level_dbfs != null ? c.level_dbfs.toFixed(1) + " dBFS" : "–"}</td><td>${c.reconnects || 0}</td></tr>${note ? `<tr><td></td><td colspan="6" class="sub" style="color:var(--warn)">${esc(note)}</td></tr>` : ""}`;
  }).join("");
}
function kiwiTable(k) {
  return `<div class="tscroll"><table><thead><tr><th>Band</th><th>Modes</th><th>Centre MHz</th><th title="The receiver's channel width (Admin > Control > Receiver bandwidth)">Width</th><th title="IQ arriving against the channel's rate">IQ arriving</th><th title="Average power of the channel, dB below full scale">Level</th><th title="Times the channel had to connect again">Reconnects</th></tr></thead><tbody>${kiwiRows(k)}</tbody></table></div>${kiwiFast(k)}`;
}
// A 36 kHz Web-888 sends 2.6 % more than it announces (0.39.1): OctoSkim measures each channel and resamples. One line.
function kiwiFast(k) {
  const c = (k.channels || []).filter(x => x.corrected && x.true_rate);
  if (!c.length) return "";
  const r = Math.round(c.reduce((a, x) => a + x.true_rate, 0) / c.length), set = c[0].rate;
  return `<div class="sub" style="margin-top:6px">The receiver sends ${r.toLocaleString()} IQ samples a second, not the ${set.toLocaleString()} it announces (${((r / set - 1) * 100).toFixed(1)} % fast). OctoSkim corrects it${c.length < (k.channels || []).length ? " on " + c.map(x => x.band + " m").join(", ") : ""}.</div>`;
}
// The Flex's frequency against the GPS-corrected Web-888, from FT8 messages both decoded in the same slot.
function kiwiFreqCheck(k, cal) {
  const f = k && k.freq_check;
  if (!f) return "";
  const hz = f.ppb * f.mhz / 1000, few = f.matches < 10;
  const word = Math.abs(f.ppb) < 50 ? "agrees with the Web-888" : `reads ${Math.abs(hz).toFixed(1)} Hz ${f.ppb > 0 ? "high" : "low"} at ${f.mhz.toFixed(1)} MHz`;
  return `<div class="sub" style="margin-top:8px"><b>Flex frequency:</b> ${word} (${f.ppb > 0 ? "+" : ""}${f.ppb} ppb, spread ${f.spread_ppb} ppb, ${f.matches} FT8 messages both heard${few ? "; more coming" : ""}). ` +
    `Signals' frequencies from the Web-888 are right when its GPS is locked.</div>${flexCalLine(cal)}`;
}
// "Correct the Flex" (0.39.1): sets the Flex's frequency offset (SmartSDR Radio Setup > RX) from the check above.
function flexCalLine(c) {
  if (!c) return "";
  const sg = v => (v > 0 ? "+" : "") + v;
  const ctl = canControl !== false;
  const undo = ctl && c.state && c.state !== "undone" ? ` <button class="small" onclick="flexCal('undo')">Put back ${sg(c.old)} ppb</button>` : "";
  let msg = "";
  if (c.state === "checking") msg = `Set the Flex's frequency offset to ${sg(c.applied)} ppb (it was ${sg(c.old)}). Checking it against fresh FT8 messages...`;
  else if (c.state === "done") msg = `<span style="color:var(--ok)">Corrected:</span> the Flex now reads ${sg(c.after)} ppb (was ${sg(c.before)}). Its frequency offset is ${sg(c.applied)} ppb (was ${sg(c.old)}).`;
  else if (c.state === "failed") msg = `<span style="color:var(--warn)">The change didn't help</span>${c.after != null ? ` (now ${sg(c.after)} ppb, was ${sg(c.before)})` : " (not enough FT8 messages to check)"}. You can put the old value back.`;
  else if (c.state === "undone") msg = `Put the Flex's frequency offset back to ${sg(c.old)} ppb.`;
  const btn = c.ready && ctl && c.state !== "checking" ? ` <button class="small" onclick="flexCal('apply')">Correct the Flex: offset ${sg(c.now)} → ${sg(c.to)} ppb</button>` : "";
  const why = !c.ready && !c.state && c.why ? `Correct the Flex: not yet, ${esc(c.why)}.` : "";
  const now = c.now != null && !c.state ? ` <span class="sub">(Flex frequency offset now ${sg(c.now)} ppb)</span>` : "";
  return msg || btn || why ? `<div class="sub" style="margin-top:6px">${msg || why}${now}${btn}${undo}</div>` : "";
}
async function flexCal(action) {
  if (action === "apply" && !confirm("Change the Flex's frequency offset (SmartSDR Settings > Radio Setup > RX)? OctoSkim checks the result and you can put the old value back.")) return;
  const r = await post("/api/flex_cal", "action=" + action);
  if (r.ok) { toast(action === "undo" ? "Put back." : "Set. Checking it over the next few minutes."); pollKiwiLive(); }
}
// The receiver itself (0.39.1, its /status page): channels, how many are in use by anyone, GPS.
function kiwiRxLine(k) {
  if (!k || !k.rx_chans) return "";
  const ours = (k.channels || []).filter(c => c.state === "running").length, others = k.users != null ? Math.max(0, k.users - ours) : null;
  const gps = k.gps_good == null ? "" : k.gps_good > 0 ? `GPS: ${k.gps_good} satellites, ${k.fixes_min || 0} fixes a minute` : `<span style="color:var(--warn)">GPS: no satellites (frequencies and the Flex check are less exact)</span>`;
  return [`${k.rx_chans} channels`, `OctoSkim uses ${ours}`, others != null ? `${others} in use by others` : "", gps, k.sw ? esc(k.sw) : ""].filter(Boolean).join(" · ");
}
// Status keeps one line; the table and the frequency check are on the Web-888 page.
function kiwiCard(k) {
  if (!k || !(k.channels || []).length) return "";
  const ch = k.channels, run = ch.filter(c => c.state === "running"), low = run.filter(c => c.rate && c.rate_measured > 0 && c.rate_measured / c.rate < 0.98);
  const f = k.freq_check, fl = f ? ` · Flex frequency ${f.ppb > 0 ? "+" : ""}${f.ppb} ppb` : "";
  const ok = run.length === ch.length && !low.length;
  return `<div class="card scard" style="grid-column: 1 / -1"><h4>Web-888 at ${esc(k.host)}</h4><div class="sub"><span style="color:${ok ? "var(--ok)" : "var(--warn)"}">${run.length} of ${ch.length} channels running${low.length ? `, ${low.length} short of IQ` : ""}</span>${fl}${k.gps_good != null ? ` · GPS ${k.gps_good} satellites` : ""} · <a href="#kiwi" data-go="kiwi">Web-888 page</a></div></div>`;
}
let kiwiLiveT = 0;
async function pollKiwiLive() {
  clearTimeout(kiwiLiveT);
  const box = $("kiwiLive");
  if (!box || box.closest("fieldset").classList.contains("hidden") || $("tab-settings").classList.contains("hidden")) return;
  let k, cal;
  try { const s = await (await fetch("/api/status")).json(); k = s.kiwi; cal = s.flex_cal; } catch (e) { kiwiLiveT = setTimeout(pollKiwiLive, 5000); return; }
  kiwiRx = k; kiwiCount();
  const rx = kiwiRxLine(k);
  box.innerHTML = (rx ? `<div class="sub" style="margin-bottom:6px"><b>Receiver:</b> ${rx}</div>` : "") + (k && (k.channels || []).length ? `<h4 class="agh">Channels now</h4>${kiwiTable(k)}${kiwiFreqCheck(k, cal)}`
    : `<p class="hint">Enter the address, tick some bands and Save. The channels then show here once skimming runs.</p>`);
  kiwiLiveT = setTimeout(pollKiwiLive, 5000);
}
