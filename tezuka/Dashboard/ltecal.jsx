// ltecal.jsx — LTE frequency calibration, shown on the "Kalibrate from RF" page.
//
// /usr/bin/ltecal (package/meshcore-sdr) finds LTE cells by their sync signal and measures
// the AD9361 reference oscillator's error against them (eNodeBs hold +-0.05 ppm and are
// usually GPS-locked), so it works where GSM, and with it kalibrate, is gone.
// api_controller.sh runs it on cmd/system/ltecal/scan <bands> and publishes
// state/system/ltecal/{status,progress,cells,result,log}; cmd/system/ltecal/stop ends it,
// cmd/system/ltecal/apply <xo Hz> applies a correction (RAM), and the existing
// cmd/system/setenv/xo_correction saves it for every boot.
const { useState: useStateLC } = React;

const LTE_BANDSETS = [
  { v: "13,12,14,5,71", l: "North America (bands 13, 12, 14, 5, 71)" },
  { v: "13,12,14", l: "North America, 700 MHz only (fastest)" },
  { v: "20,8,28,3", l: "Europe (bands 20, 8, 28, 3)" },
  { v: "28,5,8,3,1", l: "Asia-Pacific (bands 28, 5, 8, 3, 1)" },
  { v: "13,12,14,5,71,26,2,25,4,66,28,20,8,3,1,7", l: "All supported bands (slow)" },
];

function lcParse(s, dflt) {
  try { return s ? JSON.parse(s) : dflt; } catch (e) { return dflt; }
}

function LteCalCard({ d }) {
  const lc = d.ltecal || {};
  const [bands, setBands] = useStateLC(LTE_BANDSETS[0].v);
  const status = lc.status || "";
  const busy = status === "scanning";
  const cells = lcParse(lc.cells, []);
  const res = lcParse(lc.result, null);
  const [done, total] = String(lc.progress || "0/0").split("/").map((x) => parseInt(x, 10) || 0);
  const pct = total ? Math.min(100, Math.round((100 * done) / total)) : 0;
  const xoNow = d.systemXoCorrection != null ? Number(d.systemXoCorrection) : d.freqCorrection != null ? Number(d.freqCorrection) : null;
  const ppmOf = (xo) => (xo / 40e6 - 1) * 1e6;
  const applied = res && xoNow != null && Math.abs(xoNow - res.xo_new) <= 1;
  const tone = status === "done" ? "ok" : status === "none" || status === "error" ? "warn" : "info";
  const label = { scanning: "Measuring", done: "Done", none: "No LTE cells found", stopped: "Stopped", error: "Error" }[status] || status;

  return (
    <Card title="LTE calibration" className="span-12"
      sub="Measures the reference oscillator against LTE base stations (held to ±0.05 ppm, usually GPS-locked). Works where GSM is gone, e.g. North America."
      right={<div style={{ display: "flex", gap: 8, alignItems: "center" }}>
        <Select value={bands} onChange={setBands} options={LTE_BANDSETS.map((b) => ({ v: b.v, l: b.l }))} />
        {busy
          ? <button className="btn ghost" onClick={() => d.publish("system/ltecal/stop", "1")}><Icon name="power" size={16} /> Stop</button>
          : <button className="btn primary" onClick={() => d.publish("system/ltecal/scan", bands)}><Icon name="search" size={16} /> Measure</button>}
      </div>}>
      {status && (
        <div style={{ display: "flex", gap: 12, alignItems: "center", marginBottom: 12 }}>
          <Pill tone={tone} dot>{label}</Pill>
          {busy && (
            <div style={{ flex: 1, height: 6, borderRadius: 3, background: "var(--border-soft)" }}>
              <div style={{ width: pct + "%", height: "100%", borderRadius: 3, background: "var(--accent)", transition: "width .4s" }} />
            </div>
          )}
          {busy && <span className="dim mono" style={{ fontSize: 12 }}>{done}/{total} frequencies · {cells.length} cell{cells.length === 1 ? "" : "s"}</span>}
        </div>
      )}
      {!status && (
        <p className="dim" style={{ marginTop: 0 }}>
          Scans the chosen LTE bands (100 kHz raster), measures up to 5 cells (about 200 ms each) and takes the median.
          Usually 10 s to 2 min. The MeshCore repeater and other radio users are paused while it runs; the radio settings are restored afterwards.
        </p>
      )}

      {cells.length > 0 && (
        <table className="ver-table compact" style={{ marginBottom: 12 }}>
          <thead><tr><th>Frequency</th><th>Band</th><th>PSS ID</th><th>Sync quality</th><th>Offset seen</th><th>Oscillator error</th></tr></thead>
          <tbody>{cells.map((c, i) => (
            <tr key={i}>
              <td className="mono">{Number(c.freq).toFixed(1)} MHz</td>
              <td className="mono">{c.band || "—"}</td>
              <td className="mono">{c.nid2}</td>
              <td className="mono">{(c.corr * 100).toFixed(0)} %</td>
              <td className="mono">{Number(c.cfo_hz).toFixed(1)} Hz</td>
              <td className="mono">{Number(c.ppm) >= 0 ? "+" : ""}{Number(c.ppm).toFixed(3)} ppm <span className="dim">± {Number(c.std_ppm).toFixed(3)}</span></td>
            </tr>
          ))}</tbody>
        </table>
      )}

      {res && (
        <div style={{ display: "flex", gap: 24, alignItems: "center", flexWrap: "wrap" }}>
          <Field label="Measured error">
            <span className="mono"><b>{res.ppm >= 0 ? "+" : ""}{Number(res.ppm).toFixed(3)} ppm</b> <span className="dim">median of {res.cells}, spread {Number(res.spread_ppm).toFixed(3)} ppm</span></span>
          </Field>
          <Field label="XO correction">
            <span className="mono">{res.xo_now} → <b>{res.xo_new}</b> Hz</span>
          </Field>
          <div style={{ marginLeft: "auto", display: "flex", gap: 8 }}>
            <button className="btn primary" disabled={busy || applied} onClick={() => d.publish("system/ltecal/apply", String(res.xo_new))}>
              <Icon name="check" size={14} /> {applied ? "Applied" : "Apply"}
            </button>
            <button className="btn ghost" disabled={busy || xoNow == null} title="Writes xo_correction to the U-Boot environment (applied at every boot)"
              onClick={() => d.publish("system/setenv/xo_correction", String(xoNow))}>
              <Icon name="save" size={14} /> Save for every boot
            </button>
          </div>
        </div>
      )}
      {xoNow != null && (
        <p className="dim" style={{ marginBottom: 0, fontSize: 12 }}>
          Current XO: <span className="mono">{xoNow} Hz ({ppmOf(xoNow) >= 0 ? "+" : ""}{ppmOf(xoNow).toFixed(3)} ppm from 40 MHz)</span>.
          {" "}Apply takes effect now and lasts until reboot; Save keeps the current value for every boot. Measure again after applying: it should read close to 0 ppm.
        </p>
      )}
    </Card>
  );
}

Object.assign(window, { LteCalCard });
