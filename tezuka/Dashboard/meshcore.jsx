// meshcore.jsx — MeshCore on the AD9361 (package/meshcore-sdr): one modem service that owns the
// radio, and MeshCore's apps sharing it, each a node of its own with its own page:
//
//   Repeater     state/meshcore/{status,online,reply}            cmd/meshcore/cli
//   Room server  state/meshcore/room/{status,online,reply}       cmd/meshcore/room/cli
//   Companion    state/meshcore/companion/{status,online}        (managed from the MeshCore app)
//   Observer     state/meshcore/observer/{status,online,reply}   cmd/meshcore/observer
//   Modem        state/meshcore/modem/{status,online,reply}      cmd/meshcore/modem
//
// On/off (and at boot) is cmd/meshcore/enabled for the repeater and cmd/meshcore/<app>/enabled
// for the others, handled by api_controller.sh (S62meshcore app NAME on|off).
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

// ---------------------------------------------------------------- shared pieces

// Last packets the modem decoded (modem status rx_log), newest first.
function McRxTable({ log }) {
  if (!log || log.length === 0) return <p className="dim" style={{ padding: 18 }}>Nothing received yet.</p>;
  return (
    <div style={{ maxHeight: 360, overflowY: "auto" }}>
      <table className="ver-table compact">
        <thead><tr><th>Time</th><th>Result</th><th>Type</th><th>Bytes</th><th>RSSI</th><th>SNR</th><th>Gain</th></tr></thead>
        <tbody>{[...log].reverse().map((e, i) => (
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
  );
}

// Radio settings of the modem service, which every MeshCore app shares (cmd/meshcore/modem).
function McRadioCard({ d, className = "span-6" }) {
  const modem = ((d.meshcore || {}).modem || {});
  const st = modem.status || null;
  const sendModem = (c) => d.publish("meshcore/modem", c);
  const [radio, setRadio] = useStateMC(null);
  const [dirty, setDirty] = useStateMC(false);
  const [gainDraft, setGainDraft] = useStateMC(null);   // null = follow the modem
  useEffectMC(() => {
    if (st && !dirty) setRadio({ freq: String(st.radio.freq), bw: st.radio.bw, sf: st.radio.sf, cr: st.radio.cr, tx: st.radio.tx_dbm });
  }, [st, dirty]);
  if (!st || !radio) {
    return <Card title="Radio" sub="Shared by every MeshCore app" className={className}>
      <p className="dim">The modem service is not running. It starts with the first MeshCore app you switch on.</p>
    </Card>;
  }
  const sdr = st.sdr || {};
  const edit = (k, v) => { setRadio((r) => ({ ...r, [k]: v })); setDirty(true); };
  const pickPreset = (v) => {
    const p = MC_PRESETS.find((x) => x.v === v);
    if (p && p.freq) { setRadio((r) => ({ ...r, freq: String(p.freq), bw: p.bw, sf: p.sf, cr: p.cr })); setDirty(true); }
  };
  const freqNum = parseFloat(radio.freq);
  const freqOk = isFinite(freqNum) && freqNum >= 137 && freqNum <= 1020;
  const radioChanged = Math.abs(freqNum - st.radio.freq) > 0.00005 || radio.bw !== st.radio.bw || radio.sf !== st.radio.sf || radio.cr !== st.radio.cr;
  const apply = () => {
    if (!freqOk) return;
    if (Number(radio.tx) !== st.radio.tx_dbm) sendModem(`tx ${radio.tx}`);
    if (radioChanged) sendModem(`radio ${freqNum} ${radio.bw} ${radio.sf} ${radio.cr}`);
    setDirty(false);
  };
  const g = gainDraft ?? (sdr.rx_agc ? "agc" : String(Math.round(sdr.rx_gain_db)));
  const liveGain = sdr.rx_agc ? "agc" : String(Math.round(sdr.rx_gain_db));
  return (
    <Card title="Radio" sub="Shared by every MeshCore app (modem service)" className={className}
      right={<button className="btn primary" disabled={!dirty || !freqOk} onClick={apply}>Apply</button>}>
      <div className="form-grid">
        <Field label="Region preset">
          <Select value={mcPresetOf({ freq: freqNum, bw: radio.bw, sf: radio.sf, cr: radio.cr })} onChange={pickPreset} options={MC_PRESETS} />
        </Field>
        <Field label="Frequency" hint={freqOk ? "" : "137–1020 MHz"}>
          <TextInput value={radio.freq} onChange={(v) => edit("freq", v)} suffix="MHz" invalid={!freqOk} />
        </Field>
        <Field label="Bandwidth">
          <Select value={String(radio.bw)} onChange={(v) => edit("bw", parseFloat(v))} options={MC_BW.map((b) => ({ v: String(b), l: `${b} kHz` }))} />
        </Field>
        <Field label="Spreading factor">
          <Select value={String(radio.sf)} onChange={(v) => edit("sf", parseInt(v))} options={MC_SF.map((s) => ({ v: String(s), l: `SF${s}` }))} />
        </Field>
        <Field label="Coding rate">
          <Select value={String(radio.cr)} onChange={(v) => edit("cr", parseInt(v))} options={MC_CR.map((c) => ({ v: String(c), l: `4/${c}` }))} />
        </Field>
        <Field label="TX power" hint="At the LibreSDR's TX1 port, before any external amplifier (about +7 dBm at most)">
          <Slider value={Number(radio.tx)} min={-30} max={7} step={1} onChange={(v) => edit("tx", v)} unit=" dBm" />
        </Field>
      </div>
      {radioChanged && <p className="dim" style={{ marginTop: 12 }}>Applies at once, for every app. All nodes in a mesh must use the same settings.</p>}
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
        <button className="btn ghost" style={{ marginTop: 10 }} disabled={g === liveGain}
          onClick={() => { sendModem(`gain ${g}`); setGainDraft(null); }}>Set RX gain (applies now, saved)</button>
      </div>
    </Card>
  );
}

// Running / Disabled pill and the start-at-boot switch of one app.
function McAppHeader({ enabled, online, onToggle, disabledReason }) {
  const status = !enabled && !online ? ["neutral", "Off"] : online ? ["ok", "Running"] : ["warn", "Starting…"];
  return (
    <div style={{ display: "flex", gap: 12, alignItems: "center" }}>
      <Pill tone={status[0]} dot>{status[1]}</Pill>
      {disabledReason ? <Pill tone="warn">{disabledReason}</Pill>
        : <Toggle on={enabled} onChange={onToggle} labels={["Off", "On (and at boot)"]} />}
    </div>
  );
}

// A console for an app that takes text commands and publishes {cmd, reply}.
function McConsole({ log, onSend, online, sub, className }) {
  const [cmd, setCmd] = useStateMC("");
  const logRef = useRefMC(null);
  useEffectMC(() => { if (logRef.current) logRef.current.scrollTop = logRef.current.scrollHeight; }, [log.length]);
  // Passwords travel in replies too; never echo them back on screen.
  const redact = (s) => String(s).replace(/^(password|set guest\.password|set ro\.password|observer set b\d\.password)\s+.*/i, "$1 ••••••").replace(/(password now:\s*).*/i, "$1••••••");
  return (
    <Card title="Console" sub={sub} className={className}>
      <div ref={logRef} className="mono" style={{ height: 180, overflowY: "auto", fontSize: 12.5, lineHeight: 1.6, background: "var(--panel-2)", borderRadius: "var(--r-sm)", padding: "8px 12px", marginBottom: 12 }}>
        {log.length === 0 ? <span className="dim">Replies appear here.</span> : log.map((e, i) => (
          <div key={i}><span className="dim">&gt; {redact(e.cmd)}</span><br />{redact(e.reply) || <span className="dim">(no reply)</span>}</div>
        ))}
      </div>
      <form onSubmit={(e) => { e.preventDefault(); onSend(cmd); setCmd(""); }} style={{ display: "flex", gap: 10 }}>
        <div style={{ flex: 1 }}><TextInput value={cmd} onChange={setCmd} placeholder="command" disabled={!online} /></div>
        <button className="btn primary" type="submit" disabled={!online || !cmd.trim()}>Send</button>
      </form>
    </Card>
  );
}

// ---------------------------------------------------------------- repeater and room server

// The two MeshCore apps that are full nodes with MeshCore's CLI and the same status document
// (control/ControlChannel.cpp).
const MC_NODE_APPS = {
  repeater: { topic: "meshcore", enabledTopic: "meshcore/enabled", title: "MeshCore repeater", what: "MeshCore simple_repeater" },
  room: { topic: "meshcore/room", enabledTopic: "meshcore/room/enabled", title: "MeshCore room server", what: "MeshCore simple_room_server" },
};

// The room server needs its own admin password before it first starts (MeshCore's default is
// "password"): these are applied before its first advert.
function McRoomSetup({ d }) {
  const [name, setName] = useStateMC("LibreSDR Room");
  const [admin, setAdmin] = useStateMC("");
  const [admin2, setAdmin2] = useStateMC("");
  const [guest, setGuest] = useStateMC("");
  const ok = admin.length >= 4 && admin === admin2 && name.trim().length > 0;
  const go = () => {
    d.publish("meshcore/room/setup_name", mcOneLine(name));
    if (guest) d.publish("meshcore/room/setup_guest", mcOneLine(guest));
    d.publish("meshcore/room/setup_password", mcOneLine(admin));
    d.publish("meshcore/room/enabled", "on");
    setAdmin(""); setAdmin2(""); setGuest("");
  };
  return (
    <Card title="Set up the room server" sub="Its own node: own identity, name and passwords" className="span-12">
      <p className="dim" style={{ marginTop: 0 }}>Choose an admin password before it starts, so it never announces itself with MeshCore's default.
        {" "}People log in to the room from the MeshCore app with the guest password (or the admin password to manage it).</p>
      <div className="form-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
        <Field label="Name"><TextInput value={name} onChange={setName} mono={false} maxLength={31} /></Field>
        <Field label="Admin password" hint="4–15 characters">
          <TextInput type="password" value={admin} onChange={setAdmin} autoComplete="new-password" maxLength={15} /></Field>
        <Field label="Admin password again" hint={admin2 && admin !== admin2 ? "Does not match" : ""}>
          <TextInput type="password" value={admin2} onChange={setAdmin2} autoComplete="new-password" maxLength={15} invalid={!!admin2 && admin !== admin2} /></Field>
        <Field label="Guest password" hint="Optional">
          <TextInput type="password" value={guest} onChange={setGuest} autoComplete="new-password" maxLength={15} /></Field>
      </div>
      <button className="btn primary" style={{ marginTop: 14 }} disabled={!ok} onClick={go}>Save and switch on</button>
    </Card>
  );
}

function MeshCoreNodePage({ d, app }) {
  const A = MC_NODE_APPS[app];
  const all = d.meshcore || {};
  const mc = (app === "repeater" ? all : all[app]) || {};
  const modem = (all.modem && all.modem.status) || null;
  const st = mc.status || null;
  const online = mc.online === "1";
  const enabled = mc.enabled === "on";
  const needsSetup = app === "room" && mc.configured !== "yes" && !online;

  const send = (cmd) => {
    const c = mcOneLine(cmd);
    if (c) d.publish(`${A.topic}/cli`, c);
  };

  // ---- node form, filled from the device until the user edits it
  const [node, setNode] = useStateMC(null);
  const [nodeDirty, setNodeDirty] = useStateMC(false);
  useEffectMC(() => {
    if (st && !nodeDirty) setNode({ name: st.name, lat: String(st.lat), lon: String(st.lon), repeat: st.repeat,
      advert: String(st.advert_interval_mins), flood: String(st.flood_advert_interval_hours) });
  }, [st, nodeDirty]);
  const editNode = (k, v) => { setNode((n) => ({ ...n, [k]: v })); setNodeDirty(true); };
  const applyNode = () => {
    if (!node || !st) return;
    if (node.name !== st.name) send(`set name ${node.name}`);
    if (parseFloat(node.lat) !== st.lat) send(`set lat ${parseFloat(node.lat) || 0}`);
    if (parseFloat(node.lon) !== st.lon) send(`set lon ${parseFloat(node.lon) || 0}`);
    if (app === "repeater" && node.repeat !== st.repeat) send(`set repeat ${node.repeat ? "on" : "off"}`);
    if (parseInt(node.advert) !== st.advert_interval_mins) send(`set advert.interval ${parseInt(node.advert) || 0}`);
    if (parseInt(node.flood) !== st.flood_advert_interval_hours) send(`set flood.advert.interval ${parseInt(node.flood) || 0}`);
    setNodeDirty(false);
  };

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

  const pk = st ? st.pubkey : "";
  const pkts = (st && st.packets) || {};
  // Radio figures come from the modem, which owns the AD9361.
  const sdr = (modem && modem.sdr) || (st && st.sdr) || {};
  const radio = (modem && modem.radio) || (st && st.radio) || null;
  const neighbors = (st && st.neighbors) || [];
  // The node hears its own adverts echoed back by neighbours; leave itself out of the lists.
  const heard = st ? (st.nodes || []).filter((x) => x.key.toUpperCase() !== String(st.pubkey || "").toUpperCase()) : [];
  const isRep = app === "repeater";

  return (
    <div className="page">
      <style>{`.mc-fill{align-self:stretch;display:flex;flex-direction:column}.mc-fill>div:last-child{flex:1;display:flex;flex-direction:column}`}</style>
      <div className="grid-12">
        <Card title={A.title} sub={`${A.what} on the AD9361 (software LoRa), through the shared modem service`}
          className="span-12" right={<McAppHeader enabled={enabled} online={online}
            disabledReason={needsSetup ? "Set up below first" : null}
            onToggle={(v) => d.publish(A.enabledTopic, v ? "on" : "off")} />}>
          {!st || !online ? (
            <p className="dim">{needsSetup ? "Give the room server a name and an admin password below; it starts as soon as you save."
              : enabled ? "Starting… it publishes its status every 5 seconds."
              : "Off. Turn it on with the switch; it also starts at boot while on."}
              {" "}MeshCore apps share the AD9361 through the modem service: retuning the RX/TX from other Tezuka pages interrupts them.</p>
          ) : (
            <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
              <div className="kv"><span>Name</span><b>{st.name}</b></div>
              <div className="kv"><span>Public key</span><b className="mono" title={pk}>{pk.slice(0, 8)}…{pk.slice(-4)}</b></div>
              <div className="kv"><span>Radio</span><b className="mono">{radio ? `${radio.freq.toFixed(3)} MHz · BW ${radio.bw} · SF${radio.sf} · CR${radio.cr}` : "—"}</b></div>
              <div className="kv"><span>TX power (TX1)</span><b className="mono">{radio ? `${radio.tx_dbm} dBm` : "—"}</b></div>
              <div className="kv"><span>Uptime</span><b className="mono">{fmtUptime(st.uptime_secs)}</b></div>
              <div className="kv"><span>Clock</span><b className="mono">{new Date(st.clock * 1000).toISOString().replace("T", " ").slice(0, 19)} UTC</b></div>
              {isRep ? <div className="kv"><span>Forwarding</span><b>{st.repeat ? "On (repeating)" : "Off"}</b></div>
                : <div className="kv"><span>Guest password</span><b>{live.guest_password_set ? "Set" : "None"}</b></div>}
              {isRep ? <div className="kv"><span>Neighbours</span><b className="mono">{neighbors.length}</b></div>
                : <div className="kv"><span>Heard nodes</span><b className="mono">{heard.length}</b></div>}
            </div>
          )}
          {st && online && <div style={{ display: "flex", gap: 10, marginTop: 16, flexWrap: "wrap" }}>
            <button className="btn ghost" onClick={() => send("advert")}><Icon name="rf" size={16} />Flood advert</button>
            <button className="btn ghost" onClick={() => send("advert.zerohop")}><Icon name="rf" size={16} />Zero-hop advert</button>
            {isRep && <button className="btn ghost" onClick={() => send("discover.neighbors")}><Icon name="rf" size={16} />Discover neighbours</button>}
            <button className="btn ghost" onClick={() => send(`time ${Math.floor(Date.now() / 1000)}`)}><Icon name="clock" size={16} />Set clock from browser</button>
            <button className="btn ghost" onClick={() => send("clear stats")}><Icon name="refresh" size={16} />Clear statistics</button>
            <button className="btn ghost" onClick={() => send("reboot")}><Icon name="refresh" size={16} />Restart {isRep ? "repeater" : "room server"}</button>
          </div>}
        </Card>

        {needsSetup && <McRoomSetup d={d} />}

        {st && online && <Card title="Traffic" sub={`This ${isRep ? "repeater" : "room server"}'s packets since it started; radio figures from the modem`} className={isRep ? "span-7 mc-fill" : "span-12"}>
          <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
            <div className="kv"><span>Received</span><b className="mono">{pkts.recv ?? "—"}</b></div>
            <div className="kv"><span>Sent</span><b className="mono">{pkts.sent ?? "—"}</b></div>
            <div className="kv"><span>Flood rx / tx</span><b className="mono">{pkts.flood_rx ?? "—"} / {pkts.flood_tx ?? "—"}</b></div>
            <div className="kv"><span>Direct rx / tx</span><b className="mono">{pkts.direct_rx ?? "—"} / {pkts.direct_tx ?? "—"}</b></div>
            <div className="kv"><span>CRC errors (modem)</span><b className="mono">{modem ? modem.packets.recv_errors : "—"}</b></div>
            <div className="kv"><span>Last RSSI / SNR</span><b className="mono">{sdr.last_rssi?.toFixed(0)} dBm / {sdr.last_snr?.toFixed(1)} dB</b></div>
            <div className="kv"><span>Noise floor</span><b className="mono">{sdr.noise_floor_dbm?.toFixed(0)} dBm</b></div>
            <div className="kv"><span>TX airtime (all apps)</span><b className="mono">{((sdr.tx_airtime_ms || 0) / 1000).toFixed(1)} s</b></div>
            <div className="kv"><span>RX gain</span><b className="mono">{sdr.rx_agc ? `Auto · ${Math.round(sdr.rx_gain_db)} dB` : `${Math.round(sdr.rx_gain_db)} dB`}</b></div>
            <div className="kv"><span>Overloaded packets</span><b className="mono" style={sdr.overloads ? { color: "var(--warn, #f5b301)" } : null}>{sdr.overloads ?? 0}</b></div>
            <div className="kv"><span>AD9361 temp</span><b className="mono">{sdr.temp_c?.toFixed(1)} °C</b></div>
            <div className="kv"><span>Transmitting</span><b>{sdr.transmitting ? "Yes" : "No"}</b></div>
          </div>
        </Card>}

        {isRep && st && online && <Card title="Neighbours" sub="Repeaters heard directly (zero hop)" className="span-5 mc-fill" pad={false}>
          {(() => {
            const byPrefix = (id) => heard.find((x) => x.key.startsWith(id.toUpperCase()));
            const isNb = (x) => neighbors.some((n) => x.key.startsWith(n.id.toUpperCase()));
            const direct = heard.filter((x) => x.hops === 0 && !isNb(x));
            const snrPct = (v) => Math.max(4, Math.min(100, ((v + 20) / 35) * 100));   // -20 .. +15 dB
            const snrCol = (v) => (v >= 5 ? "#4cd08a" : v >= -5 ? "#f5b301" : "#ff6b6b");
            return <>
              <div style={{ padding: "12px 14px", display: "flex", flexDirection: "column", gap: 10 }}>
                {neighbors.length === 0 ? <p className="dim" style={{ margin: 6 }}>No neighbouring repeaters heard yet. Press Discover.</p> :
                  neighbors.map((n) => {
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

        {st && online && <Card title="Map" className="span-12" pad={false}
          sub={`Nodes whose adverts this node heard (${heard.length}; ${heard.filter((x) => x.lat != null).length} share a location). Square = repeater, round = companion/room/sensor, white ring = heard directly${isRep ? ", dashed line = neighbour" : ""}.`}>
          {(() => {
            const nodes = heard.filter((x) => x.lat != null);
            const self = st.lat || st.lon ? { lat: st.lat, lon: st.lon } : null;
            const nb = new Set(neighbors.map((x) => x.id.toUpperCase()));
            const links = nodes.filter((x) => [...nb].some((id) => x.key.startsWith(id)));
            return nodes.length === 0 && !self ? (
              <p className="dim" style={{ padding: 18 }}>No locations yet. Nodes appear when this node hears an advert that shares a location.
                {" "}Set this node's latitude/longitude (Node card) to put it on the map too.</p>
            ) : <div style={{ padding: 12 }}><McMap points={nodes} self={self} links={links} />
              {!self && <p className="dim" style={{ marginTop: 8 }}>Tip: set this node's latitude/longitude in the Node card to show it{isRep ? " and its neighbour links" : ""}.</p>}</div>;
          })()}
        </Card>}

        {st && online && heard.length > 0 && <Card title="Heard nodes" sub="Every node whose advert was heard, newest first (hops 0 = heard directly)" className="span-6" pad={false}>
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

        {st && online && <Card title="Recent receptions" sub="Last 40 packets the modem decoded (for every app), including ones that failed their CRC" className={heard.length > 0 ? "span-6" : "span-12"} pad={false}>
          <McRxTable log={(modem && modem.rx_log) || st.rx_log} />
        </Card>}

        {isRep && st && online && <McRadioCard d={d} />}

        {st && online && node && <Card title="Node" sub="Identity and advertising" className="span-6"
          right={<button className="btn primary" disabled={!nodeDirty} onClick={applyNode}>Apply</button>}>
          <div className="form-grid">
            <Field label="Name"><TextInput value={node.name} onChange={(v) => editNode("name", v)} mono={false} maxLength={31} /></Field>
            {isRep && <Field label="Forward packets"><Toggle on={node.repeat} onChange={(v) => editNode("repeat", v)} labels={["Off", "Repeating"]} /></Field>}
            <Field label="Latitude"><TextInput value={node.lat} onChange={(v) => editNode("lat", v)} /></Field>
            <Field label="Longitude"><TextInput value={node.lon} onChange={(v) => editNode("lon", v)} /></Field>
            <Field label="Zero-hop advert interval" hint="0 = off"><TextInput value={node.advert} onChange={(v) => editNode("advert", v)} suffix="min" /></Field>
            <Field label="Flood advert interval" hint="0 = off"><TextInput value={node.flood} onChange={(v) => editNode("flood", v)} suffix="h" /></Field>
          </div>
        </Card>}

        {st && online && <Card title="Access" sub="Passwords for logging in from the MeshCore app" className="span-6">
          <div className="form-grid">
            <Field label="Admin password" hint="Change the default before deploying">
              <TextInput type="password" value={adminPw} onChange={setAdminPw} autoComplete="new-password" maxLength={15} />
            </Field>
            <Field label="Guest password" hint={isRep ? "Read-only access; empty = none" : "What people use to join the room; empty = none"}>
              <TextInput type="password" value={guestPw} onChange={setGuestPw} autoComplete="new-password" maxLength={15} />
            </Field>
          </div>
          <div style={{ display: "flex", gap: 10, marginTop: 16 }}>
            <button className="btn ghost" disabled={!adminPw} onClick={() => { send(`password ${adminPw}`); setAdminPw(""); }}>Set admin password</button>
            <button className="btn ghost" onClick={() => { send(`set guest.password ${guestPw}`); setGuestPw(""); }}>Set guest password</button>
          </div>
        </Card>}

        {!isRep && st && online && <Card title="Radio" sub="Shared by every MeshCore app" className="span-6">
          <p className="dim" style={{ marginTop: 0 }}>Frequency, bandwidth, SF, CR, TX power and RX gain belong to the modem service, which
            {" "}every MeshCore app on this LibreSDR shares. Change them on the MeshCore Repeater or Radio (modem) page.</p>
        </Card>}

        {st && online && <Card title="All settings" sub={`Every other ${isRep ? "repeater" : "room server"} setting, as in the MeshCore app's admin screen`} className="span-12"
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

        {isRep && st && online && <Card title="Internet reporting" sub="Now an app of its own" className="span-6">
          <p className="dim" style={{ marginTop: 0 }}>Reporting packets to MQTT analyzer sites is the <b>MeshCore Observer</b> app (in the menu under
            {" "}MeshCore Repeater). It is a node of its own with its own key and name, and starts from this repeater's earlier
            {" "}reporting settings. On the analyzer sites it shows up as a new observer.</p>
        </Card>}

        <McConsole log={mc.replyLog || []} onSend={send} online={online} className={st && online ? "span-6" : "span-12"}
          sub="MeshCore CLI — the same commands as the serial console (try: ver, get radio, neighbors, stats-core)" />
      </div>
    </div>
  );
}

function MeshCorePage({ d }) { return <MeshCoreNodePage d={d} app="repeater" />; }
function MeshCoreRoomPage({ d }) { return <MeshCoreNodePage d={d} app="room" />; }

// ---------------------------------------------------------------- companion

function MeshCoreCompanionPage({ d }) {
  const mc = ((d.meshcore || {}).companion || {});
  const st = mc.status || null;
  const online = mc.online === "1";
  const enabled = mc.enabled === "on";
  const host = window.location.hostname;
  const pk = st ? st.pubkey : "";
  return (
    <div className="page">
      <div className="grid-12">
        <Card title="MeshCore companion" sub="MeshCore companion_radio on the AD9361, through the shared modem service" className="span-12"
          right={<McAppHeader enabled={enabled} online={online} onToggle={(v) => d.publish("meshcore/companion/enabled", v ? "on" : "off")} />}>
          {!st || !online ? (
            <p className="dim">{enabled ? "Starting…" : "Off. Turn it on with the switch; it also starts at boot while on."}
              {" "}The companion is your own chat node, used from the MeshCore phone or desktop app, like a LoRa companion radio.</p>
          ) : (
            <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
              <div className="kv"><span>Name</span><b>{st.name}</b></div>
              <div className="kv"><span>Public key</span><b className="mono" title={pk}>{pk.slice(0, 8)}…{pk.slice(-4)}</b></div>
              <div className="kv"><span>Contacts</span><b className="mono">{st.contacts} / {st.max_contacts}</b></div>
              <div className="kv"><span>App</span><b>{st.app ? <span title={st.app.peer}>Connected · {st.app.peer.split(":")[0]}</span> : "Not connected"}</b></div>
              <div className="kv"><span>Radio</span><b className="mono">{st.radio.freq.toFixed(3)} MHz · BW {st.radio.bw} · SF{st.radio.sf} · CR{st.radio.cr}</b></div>
              <div className="kv"><span>Uptime</span><b className="mono">{fmtUptime(st.uptime_secs)}</b></div>
              <div className="kv"><span>Packets received</span><b className="mono">{st.packets.recv}</b></div>
              <div className="kv"><span>Packets sent</span><b className="mono">{st.packets.sent}</b></div>
            </div>
          )}
        </Card>
        <Card title="Connect the MeshCore app" sub="Over your network (TCP), the way MeshCore's WiFi companions work" className="span-7">
          <ol style={{ margin: 0, paddingLeft: 18, lineHeight: 1.9 }}>
            <li>Open the MeshCore app on your phone or computer, on the same network as this LibreSDR.</li>
            <li>Connect a new device by <b>TCP / IP address</b> (not Bluetooth or USB).</li>
            <li>Address <b className="mono">{host}</b>, port <b className="mono">{st ? st.port : 5000}</b>.</li>
          </ol>
          <p className="dim" style={{ marginBottom: 0 }}>Name, contacts, channels, messages, traces and the companion's other settings are all
            {" "}managed from the app, as with any MeshCore companion. One app can be connected at a time; a new connection replaces the old one.</p>
        </Card>
        <Card title="Good to know" className="span-5">
          <ul style={{ margin: 0, paddingLeft: 18, lineHeight: 1.7 }}>
            <li>Like MeshCore's WiFi companions, the port has no login: anyone on your network can connect. Keep it on a trusted network.</li>
            <li>Radio settings (frequency, SF, TX power) are shared by every MeshCore app and set on the Repeater or Radio (modem) page; the app's radio settings do not change the LibreSDR's.</li>
            <li>The companion has its own identity, separate from the repeater's.</li>
          </ul>
        </Card>
      </div>
    </div>
  );
}

// ---------------------------------------------------------------- observer

function MeshCoreObserverPage({ d }) {
  const mc = ((d.meshcore || {}).observer || {});
  const st = mc.status || null;
  const online = mc.online === "1";
  const enabled = mc.enabled === "on";
  const obs = (st && st.observer) || null;
  const send = (c) => { const x = mcOneLine(c); if (x) d.publish("meshcore/observer", x); };
  const obsSet = (k, v) => send(`observer set ${k} ${v}`);
  const [obsDraft, setObsDraft] = useStateMC({});
  const obsVal = (k, cur) => (k in obsDraft ? obsDraft[k] : cur ?? "");
  const obsApplyText = (k) => { if (k in obsDraft) { obsSet(k, obsDraft[k]); const n = { ...obsDraft }; delete n[k]; setObsDraft(n); } };
  const pk = st ? st.pubkey : "";
  return (
    <div className="page">
      <div className="grid-12">
        <Card title="MeshCore observer" sub="Reports every packet the LibreSDR hears to MQTT analyzer sites. Never transmits." className="span-12"
          right={<McAppHeader enabled={enabled} online={online} onToggle={(v) => d.publish("meshcore/observer/enabled", v ? "on" : "off")} />}>
          {!st || !online ? (
            <p className="dim">{enabled ? "Starting…" : "Off. Turn it on with the switch; it also starts at boot while on."}
              {" "}The observer is a node of its own, with its own key and name: on the analyzer sites it appears as a separate observer.
              {" "}On first start it takes the repeater's earlier reporting settings.</p>
          ) : (
            <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
              <div className="kv"><span>Name</span><b>{obs ? obs.name : "—"}</b></div>
              <div className="kv"><span>Public key</span><b className="mono" title={pk}>{pk.slice(0, 8)}…{pk.slice(-4)}</b></div>
              <div className="kv"><span>Radio</span><b className="mono">{st.modem.radio}</b></div>
              <div className="kv"><span>Modem</span><b>{st.modem.connected ? "Connected" : "Not connected"}</b></div>
              <div className="kv"><span>Packets heard</span><b className="mono">{st.heard}</b></div>
              <div className="kv"><span>Noise floor</span><b className="mono">{st.modem.noise_floor_dbm.toFixed(0)} dBm</b></div>
              <div className="kv"><span>Uptime</span><b className="mono">{fmtUptime(st.uptime)}</b></div>
              <div className="kv"><span>Reporting</span><b>{obs && obs.enabled ? "On" : "Off"}</b></div>
            </div>
          )}
        </Card>

        {st && online && obs && <Card title="Internet reporting" className="span-12"
          sub="Every packet this LibreSDR hears, plus the observer's status, to MQTT analyzer sites (meshcore/IATA/public key/...)."
          right={<Toggle on={obs.enabled} onChange={(v) => obsSet("enabled", v ? "on" : "off")} labels={["Off", "Reporting"]} />}>
          {obs.problem && <div style={{ marginBottom: 12 }}><Pill tone="warn" dot>{obs.problem}</Pill></div>}
          <div className="form-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
            <Field label="Observer name" hint="Shown on the analyzer sites">
              <TextInput value={obsVal("name", obs.name)} onChange={(v) => setObsDraft({ ...obsDraft, name: v })} mono={false} maxLength={31} />
            </Field>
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
            <button className="btn ghost" disabled={!["name", "iata", "email", "owner"].some((k) => k in obsDraft)}
              onClick={() => ["name", "iata", "email", "owner"].forEach(obsApplyText)}>Save</button>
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

        {st && online && <Card title="Recently heard" sub="Last 50 packets the observer reported, newest first" className="span-7" pad={false}>
          {(st.recent || []).length === 0 ? <p className="dim" style={{ padding: 18 }}>Nothing heard yet.</p> : (
            <div style={{ maxHeight: 360, overflowY: "auto" }}>
              <table className="ver-table compact">
                <thead><tr><th>Time</th><th>Type</th><th>Route</th><th>Bytes</th><th>RSSI</th><th>SNR</th><th>Hash</th></tr></thead>
                <tbody>{st.recent.map((e, i) => (
                  <tr key={i}><td className="mono">{new Date(e.t * 1000).toLocaleTimeString()}</td>
                    <td>{MC_PTYPE[e.type] || e.type}</td><td>{e.route === "D" ? "Direct" : "Flood"}</td><td className="mono">{e.len}</td>
                    <td className="mono">{e.rssi} dBm</td><td className="mono">{e.snr.toFixed(1)}</td><td className="mono dim">{e.hash}</td></tr>
                ))}</tbody>
              </table>
            </div>
          )}
        </Card>}

        <McConsole log={mc.replyLog || []} onSend={send} online={online} className={st && online ? "span-5" : "span-12"}
          sub="Observer commands (try: status, observer, observer reconnect)" />
      </div>
    </div>
  );
}

// ---------------------------------------------------------------- modem

function MeshCoreModemPage({ d }) {
  const all = d.meshcore || {};
  const mc = all.modem || {};
  const st = mc.status || null;
  const online = mc.online === "1";
  const sendModem = (c) => { const x = mcOneLine(c); if (x) d.publish("meshcore/modem", x); };
  const apps = [["repeater", "Repeater", all.enabled], ["companion", "Companion", (all.companion || {}).enabled],
    ["room", "Room server", (all.room || {}).enabled], ["observer", "Observer", (all.observer || {}).enabled]];
  const sdr = (st && st.sdr) || {};
  const [cal, setCal] = useStateMC(null);
  return (
    <div className="page">
      <div className="grid-12">
        <Card title="MeshCore radio (modem service)" className="span-12"
          sub="Owns the AD9361 and runs the LoRa modem in software; the MeshCore apps share it (MeshCore's KISS modem protocol on 127.0.0.1:5020)"
          right={<Pill tone={online ? "ok" : "neutral"} dot>{online ? "Running" : "Off"}</Pill>}>
          {!st || !online ? <p className="dim">The modem runs while at least one MeshCore app is on, and stops (handing the radio back to the other Tezuka pages) when the last one is switched off.</p> : (
            <div className="kv-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
              <div className="kv"><span>Radio</span><b className="mono">{st.radio.freq.toFixed(3)} MHz · BW {st.radio.bw} · SF{st.radio.sf} · CR{st.radio.cr}</b></div>
              <div className="kv"><span>TX power (TX1)</span><b className="mono">{st.radio.tx_dbm} dBm</b></div>
              <div className="kv"><span>Uptime</span><b className="mono">{fmtUptime(st.uptime_secs)}</b></div>
              <div className="kv"><span>Apps connected</span><b className="mono">{(st.clients || []).length}</b></div>
              <div className="kv"><span>Packets received</span><b className="mono">{st.packets.recv}</b></div>
              <div className="kv"><span>Packets sent</span><b className="mono">{st.packets.sent}</b></div>
              <div className="kv"><span>CRC errors</span><b className="mono">{st.packets.recv_errors}</b></div>
              <div className="kv"><span>Noise floor</span><b className="mono">{sdr.noise_floor_dbm?.toFixed(0)} dBm</b></div>
              <div className="kv"><span>Last RSSI / SNR</span><b className="mono">{sdr.last_rssi?.toFixed(0)} dBm / {sdr.last_snr?.toFixed(1)} dB</b></div>
              <div className="kv"><span>TX airtime</span><b className="mono">{((sdr.tx_airtime_ms || 0) / 1000).toFixed(1)} s</b></div>
              <div className="kv"><span>RX sample gaps</span><b className="mono">{sdr.rx_gaps ?? 0}</b></div>
              <div className="kv"><span>AD9361 temp</span><b className="mono">{sdr.temp_c?.toFixed(1)} °C</b></div>
            </div>
          )}
          <div style={{ display: "flex", gap: 8, marginTop: 16, flexWrap: "wrap" }}>
            {apps.map(([k, l, en]) => <Pill key={k} tone={en === "on" ? "ok" : "neutral"} dot>{l}: {en === "on" ? "on" : "off"}</Pill>)}
          </div>
        </Card>

        <McRadioCard d={d} />

        {st && online && <Card title="Apps on the modem" sub="Each app is a MeshCore node of its own" className="span-6" pad={false}>
          {(st.clients || []).length === 0 ? <p className="dim" style={{ padding: 18 }}>No app connected.</p> : (
            <table className="ver-table compact">
              <thead><tr><th>#</th><th>Connected</th><th>Packets to app</th><th>Sent by app</th></tr></thead>
              <tbody>{st.clients.map((c) => (
                <tr key={c.id}><td className="mono">{c.id}</td><td>{new Date(c.since * 1000).toLocaleString()}</td>
                  <td className="mono">{c.rx}</td><td className="mono">{c.tx}</td></tr>
              ))}</tbody>
            </table>
          )}
          <div style={{ padding: "12px 14px", borderTop: "1px solid var(--border-soft)" }}>
            <Field label="RSSI calibration" hint="Offset added to the RSSI the modem reports (dB)">
              <div style={{ display: "flex", gap: 10 }}>
                <TextInput value={cal ?? String(sdr.rssi_cal ?? "")} onChange={setCal} suffix="dB" />
                <button className="btn ghost" disabled={cal === null || !isFinite(parseFloat(cal))} onClick={() => { sendModem(`cal ${parseFloat(cal)}`); setCal(null); }}>Set</button>
              </div>
            </Field>
          </div>
        </Card>}

        {st && online && <Card title="Recent receptions" sub="Last 40 packets decoded, including ones that failed their CRC" className="span-12" pad={false}>
          <McRxTable log={st.rx_log} />
        </Card>}
      </div>
    </div>
  );
}

Object.assign(window, { MeshCorePage, MeshCoreRoomPage, MeshCoreCompanionPage, MeshCoreObserverPage, MeshCoreModemPage });
