// meshcore.jsx — MeshCore on the AD9361 (package/meshcore-sdr): one modem service that owns the
// radio, and MeshCore's apps sharing it, each a node of its own with its own page:
//
//   Repeater     state/meshcore/{status,online,reply}            cmd/meshcore/cli
//   Room server  state/meshcore/room/{status,online,reply}       cmd/meshcore/room/cli
//   Companion    state/meshcore/companion/{status,online}        (managed from the MeshCore app)
//   Observer     state/meshcore/observer/{status,online,reply}   cmd/meshcore/observer/cli
//                (MeshCore's repeater with repeat off, reporting to MQTT analyzers)
//   Modem        state/meshcore/modem/{status,online,reply}      cmd/meshcore/modem
//
// Menu: MeshCore (overview: apps, shared radio, packet log), then Repeater, Companion, Room
// Server and Observer. On/off (and at boot) is cmd/meshcore/enabled for the repeater and cmd/meshcore/<app>/enabled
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

// Nodes known by key, for names in the packet logs: every advert the apps heard, and the
// apps on this LibreSDR themselves.
function mcKnownNodes(all) {
  const out = [];
  const seen = new Set();
  const add = (key, name, own) => {
    if (!key || seen.has(key.toUpperCase())) return;
    seen.add(key.toUpperCase());
    out.push({ key: key.toUpperCase(), name, own });
  };
  [["repeater", all], ["room", all.room], ["observer", all.observer], ["companion", all.companion]].forEach(([, a]) => {
    const st = a && a.status;
    if (!st) return;
    add(st.pubkey, st.name || (st.observer && st.observer.name), true);
    (st.nodes || []).forEach((x) => add(x.key, x.name, false));
  });
  return out;
}
// A public key prefix or path hash (hex) as a name: unique match, several, or the hex itself.
function mcNameFor(nodes, hex) {
  if (!hex) return null;
  const h = hex.toUpperCase();
  const m = nodes.filter((x) => x.key.startsWith(h) && x.name);
  if (m.length === 0) return <span className="mono dim">{h}</span>;
  const t = m.map((x) => x.name).join(" / ");
  return <span title={`${h}: ${t}`} style={m[0].own ? { color: "#5bb1f5" } : null}>{m[0].name}{m.length > 1 ? <span className="dim"> +{m.length - 1}</span> : null}</span>;
}
const MC_PUBLIC_CHANNEL_HASH = "11";   // first byte of SHA-256 of MeshCore's Public channel key
function mcWho(e, nodes) {
  if (!e.ok) return "—";
  const from = e.name ? <span>{e.name}</span> : mcNameFor(nodes, e.from);
  const to = !e.to ? null : e.to[0] === "#"
    ? <span>{e.to.slice(1).toUpperCase() === MC_PUBLIC_CHANNEL_HASH ? "Public" : <span className="mono">channel {e.to.slice(1).toUpperCase()}</span>}</span>
    : mcNameFor(nodes, e.to);
  return (
    <span>
      {from || (to ? <span className="dim">?</span> : <span className="dim">—</span>)}
      {to && <span className="dim"> → </span>}{to}
      {e.via && <span className="dim"> · via </span>}{e.via && mcNameFor(nodes, e.via)}
    </span>
  );
}

// Last packets the modem decoded (modem status rx_log), newest first.
function McRxTable({ log, nodes = [] }) {
  if (!log || log.length === 0) return <p className="dim" style={{ padding: 18 }}>Nothing received yet.</p>;
  return (
    <div style={{ maxHeight: 360, overflowY: "auto" }}>
      <table className="ver-table compact">
        <thead><tr><th>Time</th><th>Result</th><th>Type</th><th title="Sender → recipient (names from the adverts heard); via = the repeater it was heard from">From → To</th><th>Bytes</th><th>RSSI</th><th>SNR</th><th>Gain</th></tr></thead>
        <tbody>{[...log].reverse().map((e, i) => (
          <tr key={i}>
            <td className="mono">{new Date(e.t * 1000).toLocaleTimeString()}</td>
            <td>{e.ok ? <span style={{ color: "#4cd08a" }}>OK</span> : <span style={{ color: "#ff6b6b" }}>CRC fail</span>}
              {e.overload && <span title="Signal at the top of the ADC range: the receiver is overloaded. Lower the RX gain or use Auto." style={{ color: "#f5b301" }}> · overload</span>}</td>
            <td>{e.ok ? `${MC_PTYPE[e.type] || e.type} · ${MC_ROUTE[e.route] || ""}` : "—"}</td>
            <td>{mcWho(e, nodes)}</td>
            <td className="mono">{e.len}</td>
            <td className="mono">{e.rssi} dBm</td><td className="mono">{e.snr.toFixed(1)}</td><td className="mono">{e.gain}</td>
          </tr>
        ))}</tbody>
      </table>
    </div>
  );
}

// QR code (ISO/IEC 18004), byte mode, error correction level M, versions 1-20. After Project
// Nayuki's QR Code generator (MIT). Returns rows of booleans (true = dark).
const MC_QR_ECC = [0, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26];
const MC_QR_BLK = [0, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16];
function mcQr(text) {
  const data = Array.from(new TextEncoder().encode(text));
  const rawMods = (v) => {
    let r = (16 * v + 128) * v + 64;
    if (v >= 2) { const n = Math.floor(v / 7) + 2; r -= (25 * n - 10) * n - 55; if (v >= 7) r -= 36; }
    return r;
  };
  const dataCw = (v) => Math.floor(rawMods(v) / 8) - MC_QR_ECC[v] * MC_QR_BLK[v];
  let ver = 1;
  while (ver <= 20 && 4 + (ver < 10 ? 8 : 16) + 8 * data.length > dataCw(ver) * 8) ver++;
  if (ver > 20) return null;
  // ---- data codewords
  const bits = [];
  const put = (val, n) => { for (let i = n - 1; i >= 0; i--) bits.push((val >>> i) & 1); };
  put(4, 4); put(data.length, ver < 10 ? 8 : 16); data.forEach((b) => put(b, 8));
  const cap = dataCw(ver) * 8;
  put(0, Math.min(4, cap - bits.length));
  put(0, (8 - (bits.length % 8)) % 8);
  for (let p = 0xec; bits.length < cap; p ^= 0xec ^ 0x11) put(p, 8);
  const cw = [];
  for (let i = 0; i < bits.length; i += 8) cw.push(bits.slice(i, i + 8).reduce((a, b) => (a << 1) | b, 0));
  // ---- Reed-Solomon error correction, blocks interleaved
  const mul = (x, y) => { let z = 0; for (let i = 7; i >= 0; i--) { z = (z << 1) ^ ((z >>> 7) * 0x11d); z ^= ((y >>> i) & 1) * x; } return z; };
  const eccLen = MC_QR_ECC[ver], nBlk = MC_QR_BLK[ver], raw = Math.floor(rawMods(ver) / 8);
  const div = new Array(eccLen).fill(0); div[eccLen - 1] = 1;
  for (let i = 0, root = 1; i < eccLen; i++, root = mul(root, 2))
    for (let j = 0; j < eccLen; j++) { div[j] = mul(div[j], root); if (j + 1 < eccLen) div[j] ^= div[j + 1]; }
  const nShort = nBlk - (raw % nBlk), shortLen = Math.floor(raw / nBlk);
  const blocks = [];
  for (let i = 0, k = 0; i < nBlk; i++) {
    const dat = cw.slice(k, k + shortLen - eccLen + (i < nShort ? 0 : 1));
    k += dat.length;
    const rem = new Array(eccLen).fill(0);
    dat.forEach((b) => { const f = b ^ rem.shift(); rem.push(0); div.forEach((c, j) => { rem[j] ^= mul(c, f); }); });
    if (i < nShort) dat.push(0);
    blocks.push(dat.concat(rem));
  }
  const all = [];
  for (let i = 0; i < blocks[0].length; i++)
    blocks.forEach((b, j) => { if (i !== shortLen - eccLen || j >= nShort) all.push(b[i]); });
  // ---- function patterns
  const N = ver * 4 + 17;
  const m = [], fn = [];
  for (let y = 0; y < N; y++) { m.push(new Array(N).fill(false)); fn.push(new Array(N).fill(false)); }
  const set = (x, y, d) => { m[y][x] = d; fn[y][x] = true; };
  for (let i = 0; i < N; i++) { set(6, i, i % 2 === 0); set(i, 6, i % 2 === 0); }
  [[3, 3], [N - 4, 3], [3, N - 4]].forEach(([cx, cy]) => {
    for (let dy = -4; dy <= 4; dy++) for (let dx = -4; dx <= 4; dx++) {
      const x = cx + dx, y = cy + dy, dist = Math.max(Math.abs(dx), Math.abs(dy));
      if (x >= 0 && x < N && y >= 0 && y < N) set(x, y, dist !== 2 && dist !== 4);
    }
  });
  if (ver > 1) {
    const n = Math.floor(ver / 7) + 2, step = Math.ceil((ver * 4 + 4) / (n * 2 - 2)) * 2;
    const pos = [6];
    for (let p = N - 7; pos.length < n; p -= step) pos.splice(1, 0, p);
    pos.forEach((ay, i) => pos.forEach((ax, j) => {
      if ((i === 0 && j === 0) || (i === 0 && j === n - 1) || (i === n - 1 && j === 0)) return;
      for (let dy = -2; dy <= 2; dy++) for (let dx = -2; dx <= 2; dx++) set(ax + dx, ay + dy, Math.max(Math.abs(dx), Math.abs(dy)) !== 1);
    }));
  }
  const format = (mask) => {
    const d = mask;   // level M = 00
    let r = d;
    for (let i = 0; i < 10; i++) r = (r << 1) ^ ((r >>> 9) * 0x537);
    const b = ((d << 10) | r) ^ 0x5412, bit = (i) => ((b >>> i) & 1) === 1;
    for (let i = 0; i <= 5; i++) set(8, i, bit(i));
    set(8, 7, bit(6)); set(8, 8, bit(7)); set(7, 8, bit(8));
    for (let i = 9; i < 15; i++) set(14 - i, 8, bit(i));
    for (let i = 0; i < 8; i++) set(N - 1 - i, 8, bit(i));
    for (let i = 8; i < 15; i++) set(8, N - 15 + i, bit(i));
    set(8, N - 8, true);
  };
  format(0);
  if (ver >= 7) {
    let r = ver;
    for (let i = 0; i < 12; i++) r = (r << 1) ^ ((r >>> 11) * 0x1f25);
    const b = (ver << 12) | r;
    for (let i = 0; i < 18; i++) {
      const d = ((b >>> i) & 1) === 1, a = N - 11 + (i % 3), c = Math.floor(i / 3);
      set(a, c, d); set(c, a, d);
    }
  }
  // ---- data, in the two-column zigzag
  for (let right = N - 1, i = 0; right >= 1; right -= 2) {
    if (right === 6) right = 5;
    for (let vert = 0; vert < N; vert++) for (let j = 0; j < 2; j++) {
      const x = right - j, y = ((right + 1) & 2) === 0 ? N - 1 - vert : vert;
      if (!fn[y][x] && i < all.length * 8) { m[y][x] = ((all[i >>> 3] >>> (7 - (i & 7))) & 1) === 1; i++; }
    }
  }
  // ---- mask: the one with the lowest penalty (runs, 2x2 blocks, finder-like patterns, balance)
  const masks = [(x, y) => (x + y) % 2, (x, y) => y % 2, (x) => x % 3, (x, y) => (x + y) % 3,
    (x, y) => (Math.floor(x / 3) + Math.floor(y / 2)) % 2, (x, y) => ((x * y) % 2) + ((x * y) % 3),
    (x, y) => (((x * y) % 2) + ((x * y) % 3)) % 2, (x, y) => (((x + y) % 2) + ((x * y) % 3)) % 2];
  const applyMask = (k) => { for (let y = 0; y < N; y++) for (let x = 0; x < N; x++) if (!fn[y][x] && masks[k](x, y) === 0) m[y][x] = !m[y][x]; };
  const penalty = () => {
    let p = 0, dark = 0;
    const line = (get) => {
      for (let a = 0; a < N; a++) {
        let run = 1, s = "";
        for (let b = 0; b < N; b++) {
          const v = get(a, b);
          s += v ? "1" : "0";
          if (b > 0) { if (v === get(a, b - 1)) { run++; if (run === 5) p += 3; else if (run > 5) p++; } else run = 1; }
        }
        p += 40 * ((s.match(/(?=10111010000|00001011101)/g) || []).length);
      }
    };
    line((a, b) => m[a][b]); line((a, b) => m[b][a]);
    for (let y = 0; y < N; y++) for (let x = 0; x < N; x++) {
      if (m[y][x]) dark++;
      if (x < N - 1 && y < N - 1 && m[y][x] === m[y][x + 1] && m[y][x] === m[y + 1][x] && m[y][x] === m[y + 1][x + 1]) p += 3;
    }
    return p + 10 * Math.floor(Math.abs(dark * 20 - N * N * 10) / (N * N));
  };
  let best = 0, bestP = Infinity;
  for (let k = 0; k < 8; k++) {
    applyMask(k); format(k);
    const p = penalty();
    if (p < bestP) { bestP = p; best = k; }
    applyMask(k);
  }
  applyMask(best); format(best);
  return m;
}

function McQr({ text, size = 176 }) {
  const m = mcQr(text);
  if (!m) return null;
  const n = m.length, q = 4;   // quiet zone
  let d = "";
  m.forEach((row, y) => row.forEach((v, x) => { if (v) d += `M${x + q} ${y + q}h1v1h-1z`; }));
  return (
    <svg width={size} height={size} viewBox={`0 0 ${n + 2 * q} ${n + 2 * q}`} shapeRendering="crispEdges" style={{ background: "#fff", borderRadius: 6, flex: "none" }}>
      <path d={d} fill="#000" />
    </svg>
  );
}

// MeshCore's contact QR code (docs/qr_codes.md): scan it in the MeshCore app (Add contact →
// Scan QR code) to add this node. Types: 1 companion, 2 repeater, 3 room server, 4 sensor.
function McIdentityCard({ name, pubkey, type, className = "span-12", note }) {
  const [copied, setCopied] = useStateMC(false);
  if (!pubkey) return null;
  const url = `meshcore://contact/add?name=${encodeURIComponent(name || "")}&public_key=${pubkey}&type=${type}`;
  const copy = () => {
    const done = () => { setCopied(true); setTimeout(() => setCopied(false), 1500); };
    if (navigator.clipboard && window.isSecureContext) navigator.clipboard.writeText(pubkey).then(done, () => {});
    else {   // plain http on the LAN: no clipboard API
      const t = document.createElement("textarea");
      t.value = pubkey; document.body.appendChild(t); t.select();
      try { document.execCommand("copy"); done(); } catch (e) { /* select by hand */ }
      document.body.removeChild(t);
    }
  };
  return (
    <Card title="Contact" sub="Scan in the MeshCore app (Add contact → Scan QR code), or copy the public key" className={className}>
      <div style={{ display: "flex", gap: 20, alignItems: "center", flexWrap: "wrap" }}>
        <McQr text={url} />
        <div style={{ flex: 1, minWidth: 260 }}>
          <div className="dim" style={{ fontSize: 12 }}>Name</div>
          <div style={{ fontWeight: 600, marginBottom: 10 }}>{name || "—"}</div>
          <div className="dim" style={{ fontSize: 12 }}>Public key</div>
          <div className="mono" style={{ wordBreak: "break-all", fontSize: 13, lineHeight: 1.5, userSelect: "all" }}>{pubkey}</div>
          <div style={{ display: "flex", gap: 10, marginTop: 12, alignItems: "center" }}>
            <button className="btn ghost" onClick={copy}><Icon name="check" size={16} />{copied ? "Copied" : "Copy key"}</button>
            <a className="btn ghost" href={url}>Open in MeshCore app</a>
          </div>
          {note && <p className="dim" style={{ marginBottom: 0 }}>{note}</p>}
        </div>
      </div>
    </Card>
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

// The MeshCore apps that are full nodes with MeshCore's CLI and the same status document
// (control/ControlChannel.cpp). The observer is MeshCore's repeater with repeat off that also
// reports what it hears to MQTT analyzers, as MeshCore observers are. type: advert type (QR).
const MC_NODE_APPS = {
  repeater: { topic: "meshcore", enabledTopic: "meshcore/enabled", title: "MeshCore repeater", what: "MeshCore simple_repeater", noun: "repeater", type: 2 },
  room: { topic: "meshcore/room", enabledTopic: "meshcore/room/enabled", title: "MeshCore room server", what: "MeshCore simple_room_server", noun: "room server", type: 3, setupName: "LibreSDR Room" },
  observer: { topic: "meshcore/observer", enabledTopic: "meshcore/observer/enabled", title: "MeshCore observer", what: "MeshCore simple_repeater with repeat off, reporting what it hears to MQTT analyzer sites,", noun: "observer", type: 2, setupName: "LibreSDR Observer" },
};

// The room server and the observer need their own admin password before they first start
// (MeshCore's default is "password"): these are applied before the node's first advert.
function McNodeSetup({ d, app }) {
  const A = MC_NODE_APPS[app];
  const isRoom = app === "room";
  const [name, setName] = useStateMC(A.setupName);
  const [nameEdited, setNameEdited] = useStateMC(false);
  // An observer from before v0.2 keeps the name it reported under (observer.conf).
  const prevName = (((d.meshcore || {})[app]) || {}).default_name;
  useEffectMC(() => { if (prevName && !nameEdited) setName(prevName); }, [prevName, nameEdited]);
  const [admin, setAdmin] = useStateMC("");
  const [admin2, setAdmin2] = useStateMC("");
  const [guest, setGuest] = useStateMC("");
  const [lat, setLat] = useStateMC("");
  const [lon, setLon] = useStateMC("");
  const num = (v) => v.trim() === "" || isFinite(parseFloat(v));
  const ok = admin.length >= 4 && admin === admin2 && name.trim().length > 0 && num(lat) && num(lon);
  const go = () => {
    const p = (k, v) => d.publish(`${A.topic}/setup_${k}`, mcOneLine(v));
    p("name", name);
    if (isRoom && guest) p("guest", guest);
    if (lat.trim()) p("lat", String(parseFloat(lat)));
    if (lon.trim()) p("lon", String(parseFloat(lon)));
    p("password", admin);
    d.publish(A.enabledTopic, "on");
    setAdmin(""); setAdmin2(""); setGuest("");
  };
  return (
    <Card title={`Set up the ${A.noun}`} sub="Its own node: own identity, name, location and passwords" className="span-12">
      <p className="dim" style={{ marginTop: 0 }}>Choose an admin password before it starts, so it never announces itself with MeshCore's default.
        {isRoom ? " People log in to the room from the MeshCore app with the guest password (or the admin password to manage it)."
          : " The observer is a MeshCore repeater node with repeat off: it never forwards packets, adverts like a repeater (with its location, so the analyzer maps can place it) and can be managed from the MeshCore app with this password."}</p>
      <div className="form-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
        <Field label="Name"><TextInput value={name} onChange={(v) => { setName(v); setNameEdited(true); }} mono={false} maxLength={31} /></Field>
        <Field label="Admin password" hint="4–15 characters">
          <TextInput type="password" value={admin} onChange={setAdmin} autoComplete="new-password" maxLength={15} /></Field>
        <Field label="Admin password again" hint={admin2 && admin !== admin2 ? "Does not match" : ""}>
          <TextInput type="password" value={admin2} onChange={setAdmin2} autoComplete="new-password" maxLength={15} invalid={!!admin2 && admin !== admin2} /></Field>
        {isRoom ? <Field label="Guest password" hint="Optional">
          <TextInput type="password" value={guest} onChange={setGuest} autoComplete="new-password" maxLength={15} /></Field> : <div />}
        <Field label="Latitude" hint="Optional, e.g. 45.4215"><TextInput value={lat} onChange={setLat} invalid={!num(lat)} /></Field>
        <Field label="Longitude" hint="Optional, e.g. -75.6972"><TextInput value={lon} onChange={setLon} invalid={!num(lon)} /></Field>
      </div>
      <button className="btn primary" style={{ marginTop: 14 }} disabled={!ok} onClick={go}>Save and switch on</button>
    </Card>
  );
}

// The room server's posts (status.posts: the last 32 MeshCore keeps, saved across restarts by the app), oldest first, and
// a box to post as the room itself (MeshCore's "room.post" command; members get it like any post).
// MeshCore's command line is 151 bytes, "room.post " included: counted in UTF-8 bytes, as an
// emoji or accented letter takes 2-4, and a cut in the middle of one would garble the post.
const MC_ROOM_POST_MAX = 140;
const mcUtf8Len = (s) => new TextEncoder().encode(s).length;
function McRoomPosts({ st, nodes, send, className }) {
  const posts = st.posts || [];
  const [text, setText] = useStateMC("");
  const box = useRefMC(null);
  const newest = posts.length ? posts[posts.length - 1].t : 0;   // (the count stops changing at 32)
  useEffectMC(() => { if (box.current) box.current.scrollTop = box.current.scrollHeight; }, [newest]);
  const post = () => {
    const t = mcOneLine(text);
    if (!t || mcUtf8Len(t) > MC_ROOM_POST_MAX) return;
    send(`room.post ${t}`);
    setText("");
  };
  const when = (t) => {
    const dt = new Date(t * 1000);
    return dt.toDateString() === new Date().toDateString() ? dt.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })
      : dt.toLocaleString([], { month: "short", day: "numeric", hour: "2-digit", minute: "2-digit" });
  };
  return (
    <Card title="Room posts" className={className} pad={false}
      sub={`What members posted to ${st.name}: the last ${posts.length} of up to 32 that MeshCore keeps (saved on the LibreSDR, so they survive restarts).`}>
      <div ref={box} style={{ maxHeight: 420, minHeight: 120, overflowY: "auto", padding: "12px 14px", display: "flex", flexDirection: "column", gap: 8 }}>
        {posts.length === 0 ? <p className="dim" style={{ margin: 6 }}>No posts yet. Posts from members who log in with the MeshCore app show up here.</p> :
          posts.map((x, i) => (
            <div key={i} style={{ alignSelf: x.self ? "flex-end" : "flex-start", maxWidth: "80%", border: "1px solid var(--border-soft)", borderRadius: 10,
              padding: "8px 12px", background: x.self ? "rgba(91,177,245,0.10)" : "rgba(255,255,255,0.03)" }}>
              <div style={{ display: "flex", justifyContent: "space-between", gap: 14, fontSize: 12, marginBottom: 3 }}>
                <b>{x.self ? <span style={{ color: "#5bb1f5" }}>{st.name} (room)</span> : mcNameFor(nodes, x.from)}</b>
                <span className="dim mono" title={new Date(x.t * 1000).toString()}>{when(x.t)}</span>
              </div>
              <div style={{ whiteSpace: "pre-wrap", wordBreak: "break-word" }}>{x.text}</div>
            </div>))}
      </div>
      <div style={{ padding: "10px 14px", borderTop: "1px solid var(--border-soft)", display: "flex", gap: 8, alignItems: "center" }}>
        <div style={{ flex: 1 }}><TextInput value={text} onChange={setText} mono={false} invalid={mcUtf8Len(text) > MC_ROOM_POST_MAX}
          placeholder={`Post to the room as ${st.name}`} onKeyDown={(e) => { if (e.key === "Enter") post(); }} /></div>
        <span className="dim mono" title="Bytes: accented letters and emoji count 2-4" style={{ fontSize: 12, minWidth: 54, textAlign: "right",
          color: mcUtf8Len(text) > MC_ROOM_POST_MAX ? "#ff6b6b" : undefined }}>{mcUtf8Len(text)}/{MC_ROOM_POST_MAX}</span>
        <button className="btn primary" disabled={!mcOneLine(text) || mcUtf8Len(mcOneLine(text)) > MC_ROOM_POST_MAX} onClick={post}>Post</button>
      </div>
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
  const needsSetup = app !== "repeater" && mc.configured !== "yes" && !online;
  const isObs = app === "observer";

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
          className="span-12" right={<McAppHeader enabled={enabled && !needsSetup} online={online}
            disabledReason={needsSetup ? "Set up below first" : null}
            onToggle={(v) => d.publish(A.enabledTopic, v ? "on" : "off")} />}>
          {!st || !online ? (
            <p className="dim">{needsSetup ? `Give the ${A.noun} a name and an admin password below; it starts as soon as you save.`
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
                : isObs ? <div className="kv"><span>Internet reporting</span><b>{st.observer && st.observer.enabled ? "On" : "Off"}</b></div>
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
            <button className="btn ghost" onClick={() => send("reboot")}><Icon name="refresh" size={16} />Restart {A.noun}</button>
          </div>}
        </Card>

        {needsSetup && <McNodeSetup d={d} app={app} />}

        {st && online && <McIdentityCard name={st.name} pubkey={pk} type={A.type} className={isObs ? "span-6" : "span-12"}
          note={isObs ? "MeshCore has no observer node type: the observer adverts as a repeater (with repeat off)." : null} />}

        {app === "room" && st && online && <McRoomPosts st={st} nodes={mcKnownNodes(all)} send={send} className="span-12" />}

        {isObs && st && online && st.observer && <McObserverReporting obs={st.observer} send={send} className="span-12" />}

        {st && online && <Card title="Traffic" sub={`This ${A.noun}'s packets since it started; radio figures from the modem`} className={isRep ? "span-7 mc-fill" : "span-12"}>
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
                          <span title="Last direct advert or Discover reply">Heard {mcAgo(n.heard_secs_ago)}</span>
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
              <thead><tr><th>Name</th><th>Type</th><th>Hops</th><th>Last advert</th><th>SNR</th></tr></thead>
              <tbody>{heard.map((x) => (
                <tr key={x.key}><td title={x.key}>{x.name || <span className="mono">{x.key.slice(0, 8)}</span>}</td>
                  <td><span style={{ color: MC_NODE_COLOR[x.type] }}>●</span> {x.type}</td>
                  <td className="mono">{x.hops >= 0 ? x.hops : "—"}</td><td>{mcAgo(x.heard_secs_ago)}</td><td className="mono">{x.snr.toFixed(1)}</td></tr>
              ))}</tbody>
            </table>
          </div>
        </Card>}

        {st && online && <Card title="Recent receptions" sub="Last 40 packets the modem decoded (for every app), including ones that failed their CRC" className={heard.length > 0 ? "span-6" : "span-12"} pad={false}>
          <McRxTable log={(modem && modem.rx_log) || st.rx_log} nodes={mcKnownNodes(all)} />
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
            <Field label="Guest password" hint={app === "room" ? "What people use to join the room; empty = none" : "Read-only access; empty = none"}>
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
            {" "}every MeshCore app on this LibreSDR shares. Change them on the MeshCore overview page.</p>
        </Card>}

        {st && online && <Card title="All settings" sub={`Every other ${A.noun} setting, as in the MeshCore app's admin screen`} className="span-12"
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
          <p className="dim" style={{ marginTop: 0 }}>Reporting packets to MQTT analyzer sites is the <b>MeshCore Observer</b> app (in the MeshCore
            {" "}menu): MeshCore's repeater with repeat off, a node of its own with its own key, name and location. It starts
            {" "}from this repeater's earlier reporting settings. On the analyzer sites it shows up as a new observer.</p>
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
        {st && online && <McIdentityCard name={st.name} pubkey={pk} type={1}
          note="This QR shares the companion as a contact (so others can message it). To use the companion itself, connect the app to it as below." />}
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
            <li>Radio settings (frequency, SF, TX power) are shared by every MeshCore app and set on the MeshCore overview page; the app's radio settings do not change the LibreSDR's.</li>
            <li>The companion has its own identity, separate from the repeater's.</li>
          </ul>
        </Card>
      </div>
    </div>
  );
}

// ---------------------------------------------------------------- observer

// The observer's MQTT analyzer settings (control/Observer.cpp, "observer set KEY VALUE").
function McObserverReporting({ obs, send, className }) {
  const obsSet = (k, v) => send(`observer set ${k} ${v}`);
  const [obsDraft, setObsDraft] = useStateMC({});
  const obsVal = (k, cur) => (k in obsDraft ? obsDraft[k] : cur ?? "");
  const obsApplyText = (k) => { if (k in obsDraft) { obsSet(k, obsDraft[k]); const n = { ...obsDraft }; delete n[k]; setObsDraft(n); } };
  return (
    <Card title="Internet reporting" className={className}
          sub="Every packet this LibreSDR hears, plus the observer's status, to MQTT analyzer sites (meshcore/IATA/public key/...)."
          right={<Toggle on={obs.enabled} onChange={(v) => obsSet("enabled", v ? "on" : "off")} labels={["Off", "Reporting"]} />}>
          {obs.problem && <div style={{ marginBottom: 12 }}><Pill tone="warn" dot>{obs.problem}</Pill></div>}
          <div className="form-grid" style={{ gridTemplateColumns: "repeat(4, 1fr)" }}>
            <Field label="Name on analyzer sites" hint="Empty = the node name">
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
        </Card>
  );
}

function MeshCoreObserverPage({ d }) { return <MeshCoreNodePage d={d} app="observer" />; }

// ---------------------------------------------------------------- overview

// The apps, for the overview: page route, menu name, icon, and where their state lives.
const MC_APPS = [
  { k: "repeater", route: "mcrepeater", label: "Repeater", icon: "repeat", what: "Relays the mesh", topic: "meshcore/enabled" },
  { k: "companion", route: "mccompanion", label: "Companion", icon: "user", what: "Your chat node, for the MeshCore app (TCP 5000)", topic: "meshcore/companion/enabled" },
  { k: "room", route: "mcroom", label: "Room Server", icon: "door", what: "A bulletin board people log in to", topic: "meshcore/room/enabled", setup: true },
  { k: "observer", route: "mcobserver", label: "Observer", icon: "analysis", what: "Reports what it hears to MQTT analyzer sites", topic: "meshcore/observer/enabled", setup: true },
];

// MeshCore on this LibreSDR: every app with its switch, the modem service that owns the
// AD9361 (radio settings shared by all apps) and everything it received.
function MeshCoreOverviewPage({ d, navigate }) {
  const all = d.meshcore || {};
  const mc = all.modem || {};
  const st = mc.status || null;
  const online = mc.online === "1";
  const sendModem = (c) => { const x = mcOneLine(c); if (x) d.publish("meshcore/modem", x); };
  const sdr = (st && st.sdr) || {};
  const [cal, setCal] = useStateMC(null);
  const go = (r) => navigate && navigate(r);
  return (
    <div className="page">
      <div className="grid-12">
        <Card title="MeshCore apps" className="span-12" pad={false}
          sub="Each app is a MeshCore node of its own (own identity and name). Switch on any of them: they share the radio through the modem service."
          right={<div style={{ display: "flex", gap: 10, alignItems: "center" }}>
            <button className="btn ghost" disabled={all.power === "off"} title="Stop and start the modem and every app that is on (about 10 s off air)"
              onClick={() => d.publish("meshcore/power", "restart")}><Icon name="refresh" size={16} />Restart MeshCore</button>
            <span className="dim">All of MeshCore</span>
            <Toggle on={all.power !== "off"} onChange={(v) => d.publish("meshcore/power", v ? "on" : "off")} labels={["Off", "On"]} />
          </div>}>
          {all.power === "off" && <p className="dim" style={{ margin: "12px 16px 0" }}>MeshCore is switched off (also after a reboot): the radio
            {" "}is free for the other Tezuka pages. Each app keeps its own switch for when MeshCore is back on; switching one on turns MeshCore on.</p>}
          <table className="ver-table compact">
            <thead><tr><th>App</th><th>Node</th><th>Status</th><th>Packets rx / tx</th><th style={{ textAlign: "right" }}>On (and at boot)</th></tr></thead>
            <tbody>{MC_APPS.map((A) => {
              const s = (A.k === "repeater" ? all : all[A.k]) || {};
              const ast = s.status || null;
              const on = s.online === "1", en = s.enabled === "on";
              const name = ast ? ast.name : null;
              const pk = ast ? ast.pubkey : null;
              const p = ast && ast.packets;
              const needsSetup = A.setup && s.configured !== "yes" && !on;
              return (
                <tr key={A.k}>
                  <td><button className="btn ghost" style={{ padding: "4px 10px" }} onClick={() => go(A.route)}><Icon name={A.icon} size={16} />{A.label}</button>
                    <div className="dim" style={{ fontSize: 12, marginTop: 2 }}>{A.what}</div></td>
                  <td>{name ? <span title={pk}>{name} <span className="mono dim">{pk ? pk.slice(0, 8) : ""}</span></span> : <span className="dim">—</span>}</td>
                  <td><Pill tone={on ? "ok" : en && !needsSetup ? "warn" : "neutral"} dot>{on ? "Running" : needsSetup ? "Not set up" : en ? "Starting…" : "Off"}</Pill></td>
                  <td className="mono">{p ? `${p.recv ?? "—"} / ${p.sent ?? "—"}` : "—"}</td>
                  <td style={{ textAlign: "right" }}>{needsSetup
                    ? <button className="btn ghost" onClick={() => go(A.route)}>Set up first →</button>
                    : <Toggle on={en} onChange={(v) => d.publish(A.topic, v ? "on" : "off")} labels={["Off", "On"]} />}</td>
                </tr>);
            })}</tbody>
          </table>
        </Card>

        <Card title="Radio (modem service)" className="span-12"
          sub="Owns the AD9361 and runs the LoRa modem in software; the apps share it (MeshCore's KISS modem protocol on 127.0.0.1:5020)"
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
          <McRxTable log={st.rx_log} nodes={mcKnownNodes(all)} />
        </Card>}
      </div>
    </div>
  );
}

// On Tezuka pages that read or drive the AD9361 through iio_ws_proxy (Radio, IQ Tape, Signal
// generator): while MeshCore's modem owns the radio they cannot get samples. Offer the main switch.
function McRadioBusy({ d }) {
  const mc = d.meshcore || {};
  if (((mc.modem || {}).online) !== "1") return null;
  return (
    <div style={{ margin: "1rem 1rem 0", padding: "12px 16px", borderRadius: 10, border: "1px solid rgba(245,179,1,0.5)",
      background: "rgba(245,179,1,0.08)", display: "flex", gap: 14, alignItems: "center", flexWrap: "wrap" }}>
      <Icon name="network" size={20} />
      <span style={{ flex: 1, minWidth: 240 }}><b>MeshCore is using the radio.</b> This page cannot receive or transmit while it is on
        {" "}(the MeshCore modem holds the AD9361 and keeps it on the mesh frequency).</span>
      <button className="btn primary" onClick={() => d.publish("meshcore/power", "off")}>Switch MeshCore off</button>
    </div>
  );
}

Object.assign(window, { McRadioBusy, MeshCorePage, MeshCoreRoomPage, MeshCoreCompanionPage, MeshCoreObserverPage, MeshCoreOverviewPage });
