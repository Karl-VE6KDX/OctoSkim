// ---------- updates (0.40.0): the line under the header, Settings > Updates ----------
let upd = null, updT = null;
const updHidden = v => localStorage.getItem("updLater") === v;
function updRender() {
  const u = upd; if (!u) return;
  $("updRunning").textContent = "OctoSkim " + u.running;
  $("updLatest").textContent = u.check_err ? "Couldn't check: " + u.check_err : !u.checked ? "Not checked yet." :
    (u.newer ? `Latest: ${u.latest}.` : "The newest version.") + ` Checked ${new Date(u.checked * 1000).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })}.`;
  $("update_auto").closest(".row").classList.toggle("hidden", !u.windows);
  const busy = ["downloading", "waiting", "installing"].includes(u.state);
  const bar = $("updBar");
  const show = busy || u.state === "failed" && u.msg && !updHidden("fail:" + u.msg) || u.newer && !updHidden(u.latest) || /^Updated from/.test(u.msg || "") && !updHidden("done:" + u.running);
  bar.classList.toggle("hidden", !show);
  if (!show) return;
  let h;
  if (busy || u.state === "failed") h = `<span>${esc(u.msg)}</span>` + (u.state === "failed" ? ` <button type="button" class="linkbtn" data-upd="hide">Hide</button>` : "");
  else if (u.newer) h = `<span><b>OctoSkim ${esc(u.latest)} is out</b> (you have ${esc(u.running)}).</span>` +
    (u.page ? ` <a href="${esc(u.page)}" target="_blank" rel="noopener" title="${esc(u.notes || u.name || "")}">What's new</a>` : "") +
    (u.can_install && canControl !== false ? ` <button type="button" class="primary" data-upd="install">Update now</button>` :
      u.windows && !u.self_update ? ` <span class="sub">Download the setup from the release page (this copy wasn't installed with the setup, so it can't update itself).</span>` :
      !u.windows ? ` <span class="sub">Download the new version from the release page.</span>` : "") +
    ` <button type="button" class="linkbtn" data-upd="later">Not now</button>`;
  else h = `<span>${esc(u.msg)}</span> <button type="button" class="linkbtn" data-upd="done">OK</button>`;
  bar.innerHTML = h;
}
async function pollUpdate() {
  clearTimeout(updT);
  try { upd = (await (await fetch("/api/status")).json()).update; } catch (e) { }
  updRender();
  const busy = upd && ["downloading", "waiting", "installing"].includes(upd.state);
  updT = setTimeout(pollUpdate, busy ? 3000 : 300000);
}
$("updBar").addEventListener("click", async e => {
  const b = e.target.closest("[data-upd]"); if (!b || !upd) return;
  const a = b.dataset.upd;
  if (a === "later") localStorage.setItem("updLater", upd.latest);
  if (a === "done") localStorage.setItem("updLater", "done:" + upd.running);
  if (a === "hide") localStorage.setItem("updLater", "fail:" + upd.msg);
  if (a === "install") {
    if (!confirm(`Install OctoSkim ${upd.latest} now?\n\nOctoSkim downloads the setup from GitHub and installs it 30 s after the next even minute. Windows asks for permission; OctoSkim then closes and starts again by itself, with your settings. Skimming stops for about a minute.`)) return;
    const r = await post("/api/update", "action=install");
    if (r.ok) toast("Downloading the update…");
    setTimeout(pollUpdate, 1500);
    return;
  }
  updRender();
});
$("updCheck").addEventListener("click", async () => {
  const r = await post("/api/update", "action=check");
  if (r.ok) { toast("Checking GitHub for a new version…"); localStorage.removeItem("updLater"); setTimeout(pollUpdate, 4000); }
});
pollUpdate();
