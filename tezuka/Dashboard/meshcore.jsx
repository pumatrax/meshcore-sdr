// meshcore.jsx — MeshCore repeater (package/meshcore-sdr): status, settings and CLI.
//
// The repeater publishes state/meshcore/status (JSON, retained, every 5 s),
// state/meshcore/online (retained, "0" via MQTT last will) and state/meshcore/reply
// ({cmd, reply} for each command), and executes MeshCore CLI commands published to
// cmd/meshcore/cli. Start-at-boot is cmd/meshcore/enabled, handled by api_controller.sh.
const { useState: useStateMC, useEffect: useEffectMC, useRef: useRefMC } = React;

// MeshCore's published region presets (docs/faq.md, docs/cli_commands.md).
const MC_PRESETS = [
  { v: "us", l: "USA / Canada (recommended)", freq: 910.525, bw: 62.5, sf: 7, cr: 5 },
  { v: "eu", l: "EU / UK (narrow)", freq: 869.618, bw: 62.5, sf: 8, cr: 5 },
  { v: "custom", l: "Custom" },
];
// Every LoRa bandwidth and spreading factor MeshCore accepts (`set radio`: bw 7-500, sf 5-12).
// The software modem picks its sample rate per bandwidth (1 MSPS, or 2 MSPS for 500 kHz).
const MC_BW = [7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125, 250, 500];
const MC_SF = [5, 6, 7, 8, 9, 10, 11, 12];
const MC_CR = [5, 6, 7, 8];

// Every other MeshCore repeater setting (the same ones the MeshCore app's repeater admin edits).
// key: field in status.settings; cmd: MeshCore CLI "set" name; kind: num | bool | choice | text.
const MC_SETTINGS = [
  { group: "Timing & airtime" },
  { key: "af", cmd: "af", kind: "num", label: "Airtime factor", hint: "Wait af × airtime after sending (1 = 50% duty cycle)" },
  { key: "rxdelay", cmd: "rxdelay", kind: "num", label: "RX delay base", hint: "Prefer stronger copies of flood packets; 0 = off" },
  { key: "txdelay", cmd: "txdelay", kind: "num", label: "Flood TX delay factor" },
  { key: "direct_txdelay", cmd: "direct.txdelay", kind: "num", label: "Direct TX delay factor" },
  { group: "Flooding" },
  { key: "flood_max", cmd: "flood.max", kind: "num", label: "Max flood hops", hint: "0–64" },
  { key: "flood_max_unscoped", cmd: "flood.max.unscoped", kind: "num", label: "Max hops, unscoped floods", hint: "0–64" },
  { key: "flood_max_advert", cmd: "flood.max.advert", kind: "num", label: "Max hops, flood adverts", hint: "0–64" },
  { key: "loop_detect", cmd: "loop.detect", kind: "choice", label: "Loop detection", options: ["off", "minimal", "moderate", "strict"] },
  { key: "path_hash_mode", cmd: "path.hash.mode", kind: "choice", label: "Path hash size", options: [["0", "1 byte"], ["1", "2 bytes"], ["2", "3 bytes"]] },
  { key: "multi_acks", cmd: "multi.acks", kind: "choice", label: "Extra ACKs", options: [["0", "Off"], ["1", "On"]] },
  { group: "Radio behaviour" },
  { key: "cad", cmd: "cad", kind: "bool", label: "Listen before talk (CAD)" },
  { key: "int_thresh", cmd: "int.thresh", kind: "num", label: "Interference threshold", hint: "dB over noise floor; 0 = off" },
  { key: "agc_reset_interval", cmd: "agc.reset.interval", kind: "num", label: "AGC reset interval", hint: "seconds; 0 = off" },
  { group: "Privacy & access" },
  { key: "advert_loc", cmd: "advert.loc", kind: "choice", label: "Location in adverts", options: [["none", "Don't share"], ["share", "Share"], ["prefs", "Use node setting"]] },
  { key: "allow_read_only", cmd: "allow.read.only", kind: "bool", label: "Allow read-only logins" },
  { key: "owner_info", cmd: "owner.info", kind: "text", label: "Owner info", hint: "Shown to people who log in; | = new line", wide: true },
];

const mcSettingStr = (v) => (typeof v === "boolean" ? (v ? "on" : "off") : String(v));

const mcOneLine = (s) => String(s).replace(/[\r\n]+/g, " ").trim();

function mcPresetOf(r) {
  const p = MC_PRESETS.find((p) => p.freq && Math.abs(p.freq - r.freq) < 0.0005 && p.bw === r.bw && p.sf === r.sf && p.cr === r.cr);
  return p ? p.v : "custom";
}

function mcAgo(secs) {
  if (secs == null) return "—";
  if (secs < 90) return `${secs}s ago`;
  if (secs < 5400) return `${Math.round(secs / 60)} min ago`;
  if (secs < 172800) return `${Math.round(secs / 3600)} h ago`;
  return `${Math.round(secs / 86400)} d ago`;
}

// MeshCore payload types (Packet.h) for the receptions list.
const MC_PTYPE = ["Request", "Response", "Text msg", "ACK", "Advert", "Group text", "Group data", "Anon request",
  "Path", "Trace", "Multipart", "Control", "?", "?", "?", "Raw"];
const MC_ROUTE = ["T-flood", "Flood", "Direct", "T-direct"];
const MC_NODE_COLOR = { repeater: "#f5b301", companion: "#5bb1f5", room: "#c68bff", sensor: "#4cd08a", unknown: "#999" };

// Web Mercator, in pixels at zoom z (256 px tiles).
const mcProj = (lat, lon, z) => {
  const s = 256 * Math.pow(2, z);
  const r = (Math.max(-85, Math.min(85, lat)) * Math.PI) / 180;
  return [((lon + 180) / 360) * s, ((1 - Math.log(Math.tan(r) + 1 / Math.cos(r)) / Math.PI) / 2) * s];
};

// Small slippy map from OpenStreetMap tiles (no library). It starts fitted to every point;
// drag to pan, wheel or double-click to zoom at the pointer, +/- to zoom, ⌂ to fit again.
// Lines from this repeater to its direct neighbours. Tiles load in the viewer's browser.
function McMap({ points, self, links }) {
  const ref = useRefMC(null);
  const [w, setW] = useStateMC(900);
  const [view, setView] = useStateMC(null);  // null = fit every point; else { z, ox, oy } once moved
  const drag = useRefMC(null);
  const wheelAcc = useRefMC(0);
  const zoomRef = useRefMC(null);
  const H = 440;
  const all = self ? [...points, self] : points;
  const has = all.length > 0;
  useEffectMC(() => {
    const el = ref.current;
    if (!el) return;
    const ro = new ResizeObserver(() => setW(el.clientWidth || 900));
    ro.observe(el);
    setW(el.clientWidth || 900);
    return () => ro.disconnect();
  }, [has]);
  useEffectMC(() => {
    const el = ref.current;
    if (!el) return;
    const onWheel = (e) => {
      e.preventDefault();
      wheelAcc.current += e.deltaY;   // trackpads send many small steps: one zoom level per ~60
      if (Math.abs(wheelAcc.current) < 60) return;
      const r = el.getBoundingClientRect();
      if (zoomRef.current) zoomRef.current(wheelAcc.current < 0 ? 1 : -1, e.clientX - r.left, e.clientY - r.top);
      wheelAcc.current = 0;
    };
    el.addEventListener("wheel", onWheel, { passive: false });
    return () => el.removeEventListener("wheel", onWheel);
  }, [has]);
  if (!has) return null;
  let z, ox, oy;
  if (view) ({ z, ox, oy } = view);
  else {
    for (z = 16; z > 2; z--) {
      const xy = all.map((p) => mcProj(p.lat, p.lon, z));
      const xs = xy.map((q) => q[0]), ys = xy.map((q) => q[1]);
      if (Math.max(...xs) - Math.min(...xs) <= w - 120 && Math.max(...ys) - Math.min(...ys) <= H - 100) break;
    }
    const xy = all.map((p) => mcProj(p.lat, p.lon, z));
    const cx = (Math.max(...xy.map((q) => q[0])) + Math.min(...xy.map((q) => q[0]))) / 2;
    const cy = (Math.max(...xy.map((q) => q[1])) + Math.min(...xy.map((q) => q[1]))) / 2;
    ox = cx - w / 2;
    oy = cy - H / 2;
  }
  // Zoom by d levels keeping the map point under (mx, my) in place.
  const zoomAt = (d, mx, my) => {
    const z2 = Math.max(2, Math.min(18, z + d));
    if (z2 === z) return;
    const k = Math.pow(2, z2 - z);
    setView({ z: z2, ox: (ox + mx) * k - mx, oy: (oy + my) * k - my });
  };
  zoomRef.current = zoomAt;
  const n = Math.pow(2, z);
  const tiles = [];
  for (let tx = Math.floor(ox / 256); tx <= Math.floor((ox + w) / 256); tx++)
    for (let ty = Math.floor(oy / 256); ty <= Math.floor((oy + H) / 256); ty++)
      if (ty >= 0 && ty < n) tiles.push([tx, ty]);
  const at = (p) => { const q = mcProj(p.lat, p.lon, z); return [q[0] - ox, q[1] - oy]; };
  const sp = self ? at(self) : null;
  const local = (e) => { const r = ref.current.getBoundingClientRect(); return [e.clientX - r.left, e.clientY - r.top]; };
  const onDown = (e) => {
    if (e.button !== 0 || e.target.closest("button,a")) return;
    drag.current = { x: e.clientX, y: e.clientY, z, ox, oy };
    e.currentTarget.setPointerCapture(e.pointerId);
  };
  const onMove = (e) => {
    const d = drag.current;
    if (!d) return;
    const dx = e.clientX - d.x, dy = e.clientY - d.y;
    if (!view && Math.abs(dx) + Math.abs(dy) < 3) return;   // a click, not a drag
    setView({ z: d.z, ox: d.ox - dx, oy: d.oy - dy });
  };
  const onUp = () => { drag.current = null; };
  const btn = { padding: "2px 10px" };
  return (
    <div ref={ref} onPointerDown={onDown} onPointerMove={onMove} onPointerUp={onUp} onPointerCancel={onUp}
      onDoubleClick={(e) => { if (!e.target.closest("button,a")) { const [mx, my] = local(e); zoomAt(1, mx, my); } }}
      style={{ position: "relative", height: H, overflow: "hidden", borderRadius: "var(--r-sm)", background: "#0e1116",
               cursor: "grab", touchAction: "none", userSelect: "none" }}>
      {tiles.map(([tx, ty]) => (
        <img key={`${z}/${tx}/${ty}`} alt="" draggable={false} src={`https://tile.openstreetmap.org/${z}/${((tx % n) + n) % n}/${ty}.png`}
          style={{ position: "absolute", left: tx * 256 - ox, top: ty * 256 - oy, width: 256, height: 256, pointerEvents: "none", filter: "invert(0.92) hue-rotate(180deg) brightness(0.9) contrast(0.9)" }} />
      ))}
      <svg width={w} height={H} style={{ position: "absolute", left: 0, top: 0, pointerEvents: "none" }}>
        {sp && links.map((p, i) => { const q = at(p); return <line key={i} x1={sp[0]} y1={sp[1]} x2={q[0]} y2={q[1]} stroke="#f5b301" strokeWidth="2" strokeDasharray="6 4" opacity="0.8" />; })}
      </svg>
      {points.map((p) => { const q = at(p); const c = MC_NODE_COLOR[p.type] || "#999"; return (
        <div key={p.key} title={`${p.name || p.key.slice(0, 8)} · ${p.type} · ${p.hops === 0 ? "direct" : p.hops > 0 ? p.hops + " hops" : "direct route"} · ${mcAgo(p.heard_secs_ago)} · SNR ${p.snr} dB`}
          style={{ position: "absolute", left: q[0] - 7, top: q[1] - 7, display: "flex", alignItems: "center", gap: 6, whiteSpace: "nowrap" }}>
          <span style={{ width: 14, height: 14, borderRadius: p.type === "repeater" ? 3 : 7, background: c, border: p.hops === 0 ? "2px solid #fff" : "2px solid #0008", boxShadow: "0 0 6px #000a" }} />
          <span style={{ fontSize: 11.5, color: "#fff", textShadow: "0 0 3px #000, 0 0 3px #000" }}>{p.name || p.key.slice(0, 8)}</span>
        </div>); })}
      {sp && <div title="This repeater" style={{ position: "absolute", left: sp[0] - 10, top: sp[1] - 10, width: 20, height: 20, borderRadius: 10, background: "#f5b301", border: "3px solid #fff", boxShadow: "0 0 10px #f5b301" }} />}
      <div style={{ position: "absolute", right: 10, top: 10, display: "flex", flexDirection: "column", gap: 6 }}>
        <button className="btn ghost" style={btn} title="Zoom in" onClick={() => zoomAt(1, w / 2, H / 2)}>+</button>
        <button className="btn ghost" style={btn} title="Zoom out" onClick={() => zoomAt(-1, w / 2, H / 2)}>−</button>
        {view && <button className="btn ghost" style={btn} title="Fit all nodes" onClick={() => setView(null)}>⌂</button>}
      </div>
      <div style={{ position: "absolute", right: 6, bottom: 4, fontSize: 10.5, color: "#ccc", textShadow: "0 0 3px #000" }}>
        © <a href="https://www.openstreetmap.org/copyright" target="_blank" rel="noreferrer" style={{ color: "#ccc" }}>OpenStreetMap</a> contributors</div>
    </div>
  );
}

function MeshCorePage({ d }) {
  const mc = d.meshcore || {};
  const st = mc.status || null;
  const online = mc.online === "1";
  const enabled = mc.enabled === "on";

  const send = (cmd) => {
    const c = mcOneLine(cmd);
    if (c) d.publish("meshcore/cli", c);
  };

  // ---- editable forms, filled from the device until the user edits them
  const [radio, setRadio] = useStateMC(null);
  const [radioDirty, setRadioDirty] = useStateMC(false);
  const [node, setNode] = useStateMC(null);
  const [nodeDirty, setNodeDirty] = useStateMC(false);
  useEffectMC(() => {
    if (!st) return;
    if (!radioDirty) setRadio({ freq: String(st.radio.freq), bw: st.radio.bw, sf: st.radio.sf, cr: st.radio.cr, tx: st.radio.tx_dbm });
    if (!nodeDirty) setNode({ name: st.name, lat: String(st.lat), lon: String(st.lon), repeat: st.repeat,
      advert: String(st.advert_interval_mins), flood: String(st.flood_advert_interval_hours) });
  }, [st, radioDirty, nodeDirty]);

  const editRadio = (k, v) => { setRadio((r) => ({ ...r, [k]: v })); setRadioDirty(true); };
  const editNode = (k, v) => { setNode((n) => ({ ...n, [k]: v })); setNodeDirty(true); };
  const pickPreset = (v) => {
    const p = MC_PRESETS.find((x) => x.v === v);
    if (p && p.freq) { setRadio((r) => ({ ...r, freq: String(p.freq), bw: p.bw, sf: p.sf, cr: p.cr })); setRadioDirty(true); }
  };

  const freqNum = radio ? parseFloat(radio.freq) : NaN;
  const freqOk = isFinite(freqNum) && freqNum >= 150 && freqNum <= 2500;
  const radioChanged = st && radio && (Math.abs(freqNum - st.radio.freq) > 0.00005 || radio.bw !== st.radio.bw || radio.sf !== st.radio.sf || radio.cr !== st.radio.cr);

  const applyRadio = () => {
    if (!radio || !freqOk) return;
    if (Number(radio.tx) !== st.radio.tx_dbm) send(`set tx ${radio.tx}`);
    if (radioChanged) {
      send(`set radio ${freqNum},${radio.bw},${radio.sf},${radio.cr}`);
      send("reboot");  // MeshCore applies radio parameters at start; the service restarts it
    }
    setRadioDirty(false);
  };

  const applyNode = () => {
    if (!node || !st) return;
    if (node.name !== st.name) send(`set name ${node.name}`);
    if (parseFloat(node.lat) !== st.lat) send(`set lat ${parseFloat(node.lat) || 0}`);
    if (parseFloat(node.lon) !== st.lon) send(`set lon ${parseFloat(node.lon) || 0}`);
    if (node.repeat !== st.repeat) send(`set repeat ${node.repeat ? "on" : "off"}`);
    if (parseInt(node.advert) !== st.advert_interval_mins) send(`set advert.interval ${parseInt(node.advert) || 0}`);
    if (parseInt(node.flood) !== st.flood_advert_interval_hours) send(`set flood.advert.interval ${parseInt(node.flood) || 0}`);
    setNodeDirty(false);
  };

  const [gainDraft, setGainDraft] = useStateMC(null);   // null = follow the device
  const [adminPw, setAdminPw] = useStateMC("");
  const [guestPw, setGuestPw] = useStateMC("");

  // ---- all settings: drafts keyed by setting, applied one CLI command each
  const [draft, setDraft] = useStateMC({});
  const live = (st && st.settings) || {};
  const settingVal = (k) => (k in draft ? draft[k] : mcSettingStr(live[k] ?? ""));
  const changedSettings = MC_SETTINGS.filter((x) => x.key && x.key in draft && draft[x.key] !== mcSettingStr(live[x.key] ?? ""));
  const applySettings = () => {
    changedSettings.forEach((x) => send(`set ${x.cmd} ${draft[x.key]}`));
    setDraft({});
  };

  // ---- observer (MQTT uplink to analyzer sites)
  const obs = (st && st.observer) || null;
  const [obsDraft, setObsDraft] = useStateMC({});
  const obsVal = (k, cur) => (k in obsDraft ? obsDraft[k] : cur ?? "");
  const obsSet = (k, v) => send(`observer set ${k} ${v}`);
  const obsApplyText = (k) => { if (k in obsDraft) { obsSet(k, obsDraft[k]); const n = { ...obsDraft }; delete n[k]; setObsDraft(n); } };

  // ---- console
  const [cmd, setCmd] = useStateMC("");
  const logRef = useRefMC(null);
  const log = mc.replyLog || [];
  useEffectMC(() => { if (logRef.current) logRef.current.scrollTop = logRef.current.scrollHeight; }, [log.length]);
  // Passwords travel in replies too; never echo them back on screen.
  const redact = (s) => String(s).replace(/^(password|set guest\.password|set ro\.password|observer set b\d\.password)\s+.*/i, "$1 ••••••").replace(/(password now:\s*).*/i, "$1••••••");

  const pk = st ? st.pubkey : "";
  const pkts = (st && st.packets) || {};
  const sdr = (st && st.sdr) || {};
  // The repeater hears its own adverts echoed back by neighbours; leave itself out of the lists.
  const heard = st ? (st.nodes || []).filter((x) => x.key.toUpperCase() !== String(st.pubkey || "").toUpperCase()) : [];
  const status = !enabled && !online ? ["neutral", "Disabled"] : online ? ["ok", "Running"] : ["warn", "Not running"];

  return (
    <div className="page">
      <style>{`.mc-fill{align-self:stretch;display:flex;flex-direction:column}.mc-fill>div:last-child{flex:1;display:flex;flex-direction:column}`}</style>
      <div className="grid-12">
        <Card title="MeshCore repeater" sub={st ? `${st.firmware} · MeshCore simple_repeater on the AD9361 (software LoRa)` : "MeshCore simple_repeater on the AD9361 (software LoRa)"}
          className="span-12" right={<div style={{ display: "flex", gap: 12, alignItems: "center" }}>
            <Pill tone={status[0]} dot>{status[1]}</Pill>
            <Toggle on={enabled} onChange={(v) => d.publish("meshcore/enabled", v ? "on" : "off")} labels={["Off at boot", "On at boot"]} />
          </div>}>
          {!st ? (
            <p className="dim">No status from the repeater yet. Turn it on with the switch; it publishes its status every 5 seconds.
              {" "}Note: while the repeater runs it owns the AD9361 receiver and transmitter. Retuning the RX/TX from other pages interrupts it (the repeater restores its settings within a few seconds).</p>
          ) : (
            <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
              <div className="kv"><span>Name</span><b>{st.name}</b></div>
              <div className="kv"><span>Public key</span><b className="mono" title={pk}>{pk.slice(0, 8)}…{pk.slice(-4)}</b></div>
              <div className="kv"><span>Radio</span><b className="mono">{st.radio.freq.toFixed(3)} MHz · BW {st.radio.bw} · SF{st.radio.sf} · CR{st.radio.cr}</b></div>
              <div className="kv"><span>TX power</span><b className="mono">{st.radio.tx_dbm} dBm</b></div>
              <div className="kv"><span>Uptime</span><b className="mono">{fmtUptime(st.uptime_secs)}</b></div>
              <div className="kv"><span>Clock</span><b className="mono">{new Date(st.clock * 1000).toISOString().replace("T", " ").slice(0, 19)} UTC</b></div>
              <div className="kv"><span>Forwarding</span><b>{st.repeat ? "On (repeating)" : "Off"}</b></div>
              <div className="kv"><span>Neighbours</span><b className="mono">{st.neighbors.length}</b></div>
            </div>
          )}
          {st && <div style={{ display: "flex", gap: 10, marginTop: 16, flexWrap: "wrap" }}>
            <button className="btn ghost" onClick={() => send("advert")}><Icon name="rf" size={16} />Flood advert</button>
            <button className="btn ghost" onClick={() => send("advert.zerohop")}><Icon name="rf" size={16} />Zero-hop advert</button>
            <button className="btn ghost" onClick={() => send("discover.neighbors")}><Icon name="rf" size={16} />Discover neighbours</button>
            <button className="btn ghost" onClick={() => send(`time ${Math.floor(Date.now() / 1000)}`)}><Icon name="clock" size={16} />Set clock from browser</button>
            <button className="btn ghost" onClick={() => send("clear stats")}><Icon name="refresh" size={16} />Clear statistics</button>
            <button className="btn ghost" onClick={() => send("reboot")}><Icon name="refresh" size={16} />Restart repeater</button>
          </div>}
        </Card>

        {st && <Card title="Traffic" sub="Since the repeater started" className="span-7 mc-fill">
          <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
            <div className="kv"><span>Received</span><b className="mono">{pkts.recv ?? "—"}</b></div>
            <div className="kv"><span>Sent</span><b className="mono">{pkts.sent ?? "—"}</b></div>
            <div className="kv"><span>Flood rx / tx</span><b className="mono">{pkts.flood_rx ?? "—"} / {pkts.flood_tx ?? "—"}</b></div>
            <div className="kv"><span>Direct rx / tx</span><b className="mono">{pkts.direct_rx ?? "—"} / {pkts.direct_tx ?? "—"}</b></div>
            <div className="kv"><span>CRC errors</span><b className="mono">{pkts.recv_errors ?? "—"}</b></div>
            <div className="kv"><span>Last RSSI / SNR</span><b className="mono">{sdr.last_rssi?.toFixed(0)} dBm / {sdr.last_snr?.toFixed(1)} dB</b></div>
            <div className="kv"><span>Noise floor</span><b className="mono">{sdr.noise_floor_dbm?.toFixed(0)} dBm</b></div>
            <div className="kv"><span>TX airtime</span><b className="mono">{((sdr.tx_airtime_ms || 0) / 1000).toFixed(1)} s</b></div>
            <div className="kv"><span>RX gain</span><b className="mono">{sdr.rx_agc ? `Auto · ${Math.round(sdr.rx_gain_db)} dB` : `${Math.round(sdr.rx_gain_db)} dB`}</b></div>
            <div className="kv"><span>Overloaded packets</span><b className="mono" style={sdr.overloads ? { color: "var(--warn, #f5b301)" } : null}>{sdr.overloads ?? 0}</b></div>
            <div className="kv"><span>AD9361 temp</span><b className="mono">{sdr.temp_c?.toFixed(1)} °C</b></div>
            <div className="kv"><span>Transmitting</span><b>{sdr.transmitting ? "Yes" : "No"}</b></div>
          </div>
        </Card>}

        {st && <Card title="Neighbours" sub="Repeaters heard directly (zero hop)" className="span-5 mc-fill" pad={false}>
          {(() => {
            const byPrefix = (id) => heard.find((x) => x.key.startsWith(id.toUpperCase()));
            const isNb = (x) => st.neighbors.some((n) => x.key.startsWith(n.id.toUpperCase()));
            const direct = heard.filter((x) => x.hops === 0 && !isNb(x));
            const snrPct = (v) => Math.max(4, Math.min(100, ((v + 20) / 35) * 100));   // -20 .. +15 dB
            const snrCol = (v) => (v >= 5 ? "#4cd08a" : v >= -5 ? "#f5b301" : "#ff6b6b");
            return <>
              <div style={{ padding: "12px 14px", display: "flex", flexDirection: "column", gap: 10 }}>
                {st.neighbors.length === 0 ? <p className="dim" style={{ margin: 6 }}>No neighbouring repeaters heard yet. Press Discover.</p> :
                  st.neighbors.map((n) => {
                    const h = byPrefix(n.id);
                    const name = n.name || (h && h.name);
                    return (
                      <div key={n.id} style={{ border: "1px solid var(--border-soft)", borderRadius: 10, padding: "10px 12px", background: "rgba(255,255,255,0.02)" }}>
                        <div style={{ display: "flex", justifyContent: "space-between", alignItems: "baseline", gap: 8 }}>
                          <b style={{ fontSize: 14 }}>{name || <span className="dim" style={{ fontWeight: 400 }}>(no advert heard yet)</span>}</b>
                          <span className="mono dim">{n.id}</span>
                        </div>
                        <div style={{ display: "flex", alignItems: "center", gap: 10, marginTop: 8 }}>
                          <div style={{ flex: 1, height: 6, borderRadius: 3, background: "var(--border-soft)" }}>
                            <div style={{ width: snrPct(n.snr) + "%", height: "100%", borderRadius: 3, background: snrCol(n.snr) }} />
                          </div>
                          <span className="mono" style={{ minWidth: 64, textAlign: "right" }}>{n.snr.toFixed(1)} dB</span>
                        </div>
                        <div className="dim" style={{ fontSize: 12, marginTop: 6, display: "flex", gap: 14, flexWrap: "wrap" }}>
                          <span>Heard {mcAgo(n.heard_secs_ago)}</span>
                          {h && h.rssi != null && <span>RSSI {h.rssi} dBm</span>}
                          {h && <span>{h.count} advert{h.count === 1 ? "" : "s"}</span>}
                          {h && h.lat != null && <span>Location {h.lat.toFixed(3)}, {h.lon.toFixed(3)}</span>}
                        </div>
                      </div>);
                  })}
              </div>
              <div style={{ padding: "2px 14px 12px", flex: 1 }}>
                <div className="dim" style={{ fontSize: 12, fontWeight: 600, margin: "4px 0 6px" }}>Other nodes heard directly ({direct.length})</div>
                {direct.length === 0 ? <p className="dim" style={{ fontSize: 12, margin: 0 }}>Companions and room servers heard with no hops show up here once they advert.</p> :
                  direct.slice(0, 8).map((x) => (
                    <div key={x.key} style={{ display: "flex", justifyContent: "space-between", gap: 8, fontSize: 12.5, padding: "4px 0", borderBottom: "1px solid var(--border-soft)" }}>
                      <span><span style={{ color: MC_NODE_COLOR[x.type] }}>●</span> {x.name || x.key.slice(0, 8)}</span>
                      <span className="mono dim">{x.snr} dB · {mcAgo(x.heard_secs_ago)}</span>
                    </div>))}
              </div>
              <div style={{ padding: "10px 14px", borderTop: "1px solid var(--border-soft)", display: "flex", justifyContent: "space-between", alignItems: "center", gap: 8 }}>
                <span className="dim" style={{ fontSize: 12 }}>Rebuilt automatically after a restart.</span>
                <button className="btn ghost" onClick={() => send("discover.neighbors")}><Icon name="rf" size={16} />Discover</button>
              </div>
            </>;
          })()}
        </Card>}

        {st && <Card title="Map" className="span-12" pad={false}
          sub={`Nodes whose adverts this repeater heard (${heard.length}; ${heard.filter((x) => x.lat != null).length} share a location). Square = repeater, round = companion/room/sensor, white ring = heard directly, dashed line = neighbour.`}>
          {(() => {
            const nodes = heard.filter((x) => x.lat != null);
            const self = st.lat || st.lon ? { lat: st.lat, lon: st.lon } : null;
            const nb = new Set(st.neighbors.map((x) => x.id.toUpperCase()));
            const links = nodes.filter((x) => [...nb].some((id) => x.key.startsWith(id)));
            return nodes.length === 0 && !self ? (
              <p className="dim" style={{ padding: 18 }}>No locations yet. Nodes appear when the repeater hears an advert that shares a location.
                {" "}Set this repeater's latitude/longitude (Node card) to put it on the map too.</p>
            ) : <div style={{ padding: 12 }}><McMap points={nodes} self={self} links={links} />
              {!self && <p className="dim" style={{ marginTop: 8 }}>Tip: set this repeater's latitude/longitude in the Node card to show it and its neighbour links.</p>}</div>;
          })()}
        </Card>}

        {st && heard.length > 0 && <Card title="Heard nodes" sub="Every node whose advert was heard, newest first (hops 0 = heard directly)" className="span-6" pad={false}>
          <div style={{ maxHeight: 360, overflowY: "auto" }}>
            <table className="ver-table compact">
              <thead><tr><th>Name</th><th>Type</th><th>Hops</th><th>Heard</th><th>SNR</th></tr></thead>
              <tbody>{heard.map((x) => (
                <tr key={x.key}><td title={x.key}>{x.name || <span className="mono">{x.key.slice(0, 8)}</span>}</td>
                  <td><span style={{ color: MC_NODE_COLOR[x.type] }}>●</span> {x.type}</td>
                  <td className="mono">{x.hops >= 0 ? x.hops : "—"}</td><td>{mcAgo(x.heard_secs_ago)}</td><td className="mono">{x.snr.toFixed(1)}</td></tr>
              ))}</tbody>
            </table>
          </div>
        </Card>}

        {st && <Card title="Recent receptions" sub="Last 40 packets the modem decoded, including ones that failed their CRC" className={heard.length > 0 ? "span-6" : "span-12"} pad={false}>
          {(st.rx_log || []).length === 0 ? <p className="dim" style={{ padding: 18 }}>Nothing received yet.</p> : (
            <div style={{ maxHeight: 360, overflowY: "auto" }}>
              <table className="ver-table compact">
                <thead><tr><th>Time</th><th>Result</th><th>Type</th><th>Bytes</th><th>RSSI</th><th>SNR</th><th>Gain</th></tr></thead>
                <tbody>{[...st.rx_log].reverse().map((e, i) => (
                  <tr key={i}>
                    <td className="mono">{new Date(e.t * 1000).toLocaleTimeString()}</td>
                    <td>{e.ok ? <span style={{ color: "#4cd08a" }}>OK</span> : <span style={{ color: "#ff6b6b" }}>CRC fail</span>}
                      {e.overload && <span title="Signal at the top of the ADC range: the receiver is overloaded. Lower the RX gain or use Auto." style={{ color: "#f5b301" }}> · overload</span>}</td>
                    <td>{e.ok ? `${MC_PTYPE[e.type] || e.type} · ${MC_ROUTE[e.route] || ""}` : "—"}</td>
                    <td className="mono">{e.len}</td>
                    <td className="mono">{e.rssi} dBm</td><td className="mono">{e.snr.toFixed(1)}</td><td className="mono">{e.gain}</td>
                  </tr>
                ))}</tbody>
              </table>
            </div>
          )}
        </Card>}

        {st && radio && <Card title="Radio" sub="Region preset or custom LoRa parameters" className="span-6"
          right={<button className="btn primary" disabled={!radioDirty || !freqOk} onClick={applyRadio}>
            {radioChanged ? "Apply & restart" : "Apply"}</button>}>
          <div className="form-grid">
            <Field label="Region preset">
              <Select value={mcPresetOf({ freq: freqNum, bw: radio.bw, sf: radio.sf, cr: radio.cr })} onChange={pickPreset} options={MC_PRESETS} />
            </Field>
            <Field label="Frequency" hint={freqOk ? "" : "150–2500 MHz"}>
              <TextInput value={radio.freq} onChange={(v) => editRadio("freq", v)} suffix="MHz" invalid={!freqOk} />
            </Field>
            <Field label="Bandwidth">
              <Select value={String(radio.bw)} onChange={(v) => editRadio("bw", parseFloat(v))} options={MC_BW.map((b) => ({ v: String(b), l: `${b} kHz` }))} />
            </Field>
            <Field label="Spreading factor">
              <Select value={String(radio.sf)} onChange={(v) => editRadio("sf", parseInt(v))} options={MC_SF.map((s) => ({ v: String(s), l: `SF${s}` }))} />
            </Field>
            <Field label="Coding rate">
              <Select value={String(radio.cr)} onChange={(v) => editRadio("cr", parseInt(v))} options={MC_CR.map((c) => ({ v: String(c), l: `4/${c}` }))} />
            </Field>
            <Field label="TX power" hint="AD9361 output tops out near +7 dBm without an external amplifier">
              <Slider value={Number(radio.tx)} min={-20} max={7} step={1} onChange={(v) => editRadio("tx", v)} unit=" dBm" />
            </Field>
          </div>
          {radioChanged && <p className="dim" style={{ marginTop: 12 }}>Changing frequency, bandwidth, SF or CR restarts the repeater. All nodes in a mesh must use the same settings.</p>}
          {(() => {
            const g = gainDraft ?? (sdr.rx_agc ? "agc" : String(Math.round(sdr.rx_gain_db)));
            const live = sdr.rx_agc ? "agc" : String(Math.round(sdr.rx_gain_db));
            return (
              <div style={{ borderTop: "1px solid var(--line)", marginTop: 16, paddingTop: 12 }}>
                <div className="form-grid">
                  <Field label="RX gain" hint="Auto (AGC) suits nodes both close and far. Manual: lower it if packets show “overload”.">
                    <Select value={g === "agc" ? "agc" : "manual"} onChange={(v) => setGainDraft(v === "agc" ? "agc" : (g === "agc" ? "40" : g))}
                      options={[{ v: "agc", l: "Auto (AGC)" }, { v: "manual", l: "Manual" }]} />
                  </Field>
                  <Field label={g === "agc" ? "Gain now" : "Manual gain"}>
                    {g === "agc" ? <b className="mono">{Math.round(sdr.rx_gain_db)} dB</b>
                      : <Slider value={Number(g)} min={0} max={73} step={1} onChange={(v) => setGainDraft(String(v))} unit=" dB" />}
                  </Field>
                </div>
                <button className="btn ghost" style={{ marginTop: 10 }} disabled={g === live}
                  onClick={() => { send(`sdr gain ${g}`); setGainDraft(null); }}>Set RX gain (applies now, saved)</button>
              </div>
            );
          })()}
        </Card>}

        {st && node && <Card title="Node" sub="Identity and advertising" className="span-6"
          right={<button className="btn primary" disabled={!nodeDirty} onClick={applyNode}>Apply</button>}>
          <div className="form-grid">
            <Field label="Name"><TextInput value={node.name} onChange={(v) => editNode("name", v)} mono={false} maxLength={31} /></Field>
            <Field label="Forward packets"><Toggle on={node.repeat} onChange={(v) => editNode("repeat", v)} labels={["Off", "Repeating"]} /></Field>
            <Field label="Latitude"><TextInput value={node.lat} onChange={(v) => editNode("lat", v)} /></Field>
            <Field label="Longitude"><TextInput value={node.lon} onChange={(v) => editNode("lon", v)} /></Field>
            <Field label="Zero-hop advert interval" hint="0 = off"><TextInput value={node.advert} onChange={(v) => editNode("advert", v)} suffix="min" /></Field>
            <Field label="Flood advert interval" hint="0 = off"><TextInput value={node.flood} onChange={(v) => editNode("flood", v)} suffix="h" /></Field>
          </div>
        </Card>}

        {st && <Card title="Access" sub="Passwords for logging in from the MeshCore app" className="span-6">
          <div className="form-grid">
            <Field label="Admin password" hint="Change the default before deploying">
              <TextInput type="password" value={adminPw} onChange={setAdminPw} autoComplete="new-password" maxLength={15} />
            </Field>
            <Field label="Guest password" hint="Read-only access; empty = none">
              <TextInput type="password" value={guestPw} onChange={setGuestPw} autoComplete="new-password" maxLength={15} />
            </Field>
          </div>
          <div style={{ display: "flex", gap: 10, marginTop: 16 }}>
            <button className="btn ghost" disabled={!adminPw} onClick={() => { send(`password ${adminPw}`); setAdminPw(""); }}>Set admin password</button>
            <button className="btn ghost" onClick={() => { send(`set guest.password ${guestPw}`); setGuestPw(""); }}>Set guest password</button>
          </div>
        </Card>}

        {st && <Card title="All settings" sub="Every other repeater setting, as in the MeshCore app's repeater admin" className="span-12"
          right={<button className="btn primary" disabled={changedSettings.length === 0} onClick={applySettings}>
            Apply{changedSettings.length ? ` (${changedSettings.length})` : ""}</button>}>
          <div className="form-grid" style={{ gridTemplateColumns: "repeat(3, 1fr)" }}>
            {MC_SETTINGS.map((x, i) => x.group ? (
              <div key={i} className="dim" style={{ gridColumn: "1 / -1", marginTop: i ? 8 : 0, fontWeight: 600 }}>{x.group}</div>
            ) : (
              <div key={x.key} style={x.wide ? { gridColumn: "1 / -1" } : null}>
                <Field label={x.label} hint={x.hint}>
                  {x.kind === "bool" ? (
                    <Toggle on={settingVal(x.key) === "on"} onChange={(v) => setDraft({ ...draft, [x.key]: v ? "on" : "off" })} labels={["Off", "On"]} />
                  ) : x.kind === "choice" ? (
                    <Select value={settingVal(x.key)} onChange={(v) => setDraft({ ...draft, [x.key]: v })}
                      options={x.options.map((o) => (Array.isArray(o) ? { v: o[0], l: o[1] } : { v: o, l: o }))} />
                  ) : (
                    <TextInput value={settingVal(x.key)} onChange={(v) => setDraft({ ...draft, [x.key]: v })} mono={x.kind === "num"} maxLength={x.kind === "text" ? 119 : 12} />
                  )}
                </Field>
              </div>
            ))}
          </div>
        </Card>}

        {st && obs && <Card title="Internet reporting (observer)" className="span-12"
          sub="Reports every packet this node hears and sends, plus its status, to MQTT analyzer sites (meshcore/IATA/public key/...). Repeating is unaffected."
          right={<Toggle on={obs.enabled} onChange={(v) => obsSet("enabled", v ? "on" : "off")} labels={["Off", "Reporting"]} />}>
          {obs.problem && <div style={{ marginBottom: 12 }}><Pill tone="warn" dot>{obs.problem}</Pill></div>}
          <div className="form-grid" style={{ gridTemplateColumns: "repeat(3, 1fr)" }}>
            <Field label="Region code (IATA)" hint="Nearest airport, e.g. JFK. Required.">
              <TextInput value={obsVal("iata", obs.iata)} onChange={(v) => setObsDraft({ ...obsDraft, iata: v.toUpperCase() })} maxLength={4} />
            </Field>
            <Field label="Owner e-mail" hint="Optional; lets you claim the node on the analyzer">
              <TextInput value={obsVal("email", obs.email)} onChange={(v) => setObsDraft({ ...obsDraft, email: v })} mono={false} maxLength={80} />
            </Field>
            <Field label="Owner public key" hint="Optional; your companion's key">
              <TextInput value={obsVal("owner", obs.owner)} onChange={(v) => setObsDraft({ ...obsDraft, owner: v })} maxLength={64} />
            </Field>
          </div>
          <div style={{ display: "flex", gap: 10, marginTop: 12 }}>
            <button className="btn ghost" disabled={!["iata", "email", "owner"].some((k) => k in obsDraft)}
              onClick={() => ["iata", "email", "owner"].forEach(obsApplyText)}>Save</button>
            <span className="dim" style={{ alignSelf: "center" }}>Topics: <span className="mono">{obs.topic_base}/packets · /status</span></span>
          </div>
          {obs.brokers.map((b, i) => {
            const n = `b${i + 1}`;
            const tk = (f) => `${n}.${f}`;
            return (
              <div key={i} style={{ borderTop: "1px solid var(--line)", marginTop: 16, paddingTop: 12 }}>
                <div style={{ display: "flex", gap: 12, alignItems: "center", marginBottom: 10 }}>
                  <b>Server {i + 1}</b>
                  <Pill tone={!b.enabled ? "neutral" : b.connected ? "ok" : "warn"} dot>
                    {!b.enabled ? "Off" : b.connected ? "Connected" : b.error ? b.error : "Connecting"}</Pill>
                  <div style={{ marginLeft: "auto" }}>
                    <Toggle on={b.enabled} onChange={(v) => obsSet(tk("enabled"), v ? "on" : "off")} labels={["Off", "On"]} />
                  </div>
                </div>
                <div className="form-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
                  <Field label="Preset">
                    <Select value="" onChange={(v) => v && obsSet(tk("preset"), v)}
                      options={[{ v: "", l: b.name || "Custom" }, ...obs.presets.map((p) => ({ v: p.id, l: p.name }))]} />
                  </Field>
                  <Field label="Server">
                    <TextInput value={obsVal(tk("server"), b.server)} onChange={(v) => setObsDraft({ ...obsDraft, [tk("server")]: v })} maxLength={120} />
                  </Field>
                  <Field label="Port">
                    <TextInput value={obsVal(tk("port"), String(b.port))} onChange={(v) => setObsDraft({ ...obsDraft, [tk("port")]: v })} maxLength={5} />
                  </Field>
                  <Field label="Transport">
                    <Select value={b.transport} onChange={(v) => obsSet(tk("transport"), v)} options={[{ v: "websockets", l: "WebSockets" }, { v: "tcp", l: "MQTT (TCP)" }]} />
                  </Field>
                  <Field label="TLS"><Toggle on={b.tls} onChange={(v) => obsSet(tk("tls"), v ? "on" : "off")} labels={["Off", "On"]} /></Field>
                  <Field label="Verify certificate"><Toggle on={b.verify} onChange={(v) => obsSet(tk("verify"), v ? "on" : "off")} labels={["Off", "On"]} /></Field>
                  <Field label="Login">
                    <Select value={b.auth} onChange={(v) => obsSet(tk("auth"), v)}
                      options={[{ v: "token", l: "Signed token (analyzers)" }, { v: "password", l: "Username / password" }, { v: "none", l: "None" }]} />
                  </Field>
                  {b.auth === "password" && <Field label="Username">
                    <TextInput value={obsVal(tk("username"), b.username)} onChange={(v) => setObsDraft({ ...obsDraft, [tk("username")]: v })} maxLength={64} />
                  </Field>}
                  {b.auth === "password" && <Field label="Password" hint={b.password_set ? "Set; type to replace" : ""}>
                    <TextInput type="password" value={obsVal(tk("password"), "")} onChange={(v) => setObsDraft({ ...obsDraft, [tk("password")]: v })} autoComplete="new-password" maxLength={64} />
                  </Field>}
                </div>
                <div style={{ marginTop: 10 }}>
                  <button className="btn ghost" disabled={!["server", "port", "username", "password"].some((f) => tk(f) in obsDraft)}
                    onClick={() => ["server", "port", "username", "password"].forEach((f) => obsApplyText(tk(f)))}>Save server {i + 1}</button>
                </div>
              </div>
            );
          })}
        </Card>}

        <Card title="Console" sub="MeshCore CLI — the same commands as the serial console (try: ver, get radio, neighbors, stats-core)" className={st ? "span-6" : "span-12"}>
          <div ref={logRef} className="mono" style={{ height: 180, overflowY: "auto", fontSize: 12.5, lineHeight: 1.6, background: "var(--panel-2)", borderRadius: "var(--r-sm)", padding: "8px 12px", marginBottom: 12 }}>
            {log.length === 0 ? <span className="dim">Replies appear here.</span> : log.map((e, i) => (
              <div key={i}><span className="dim">&gt; {redact(e.cmd)}</span><br />{redact(e.reply) || <span className="dim">(no reply)</span>}</div>
            ))}
          </div>
          <form onSubmit={(e) => { e.preventDefault(); send(cmd); setCmd(""); }} style={{ display: "flex", gap: 10 }}>
            <div style={{ flex: 1 }}><TextInput value={cmd} onChange={setCmd} placeholder="command" disabled={!online} /></div>
            <button className="btn primary" type="submit" disabled={!online || !cmd.trim()}>Send</button>
          </form>
        </Card>
      </div>
    </div>
  );
}

Object.assign(window, { MeshCorePage });
