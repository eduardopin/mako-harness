// Collie trick "warpgrid-dash": live WarpGrid GPU/KV telemetry + MAKO daemon & Collie durable status.
import { existsSync } from "node:fs";
import { createConnection } from "node:net";
import { clip, now, run, v, type Icon, type Node, type Tone } from "./trick.ts";

interface WgRawStatus {
  backend?: string;
  model?: string;
  version?: string;
  online?: boolean;
  max_slots?: number;
  max_seq_len?: number;
  uptime_s?: number;
  decode_tps?: number;
  vram_used_mib?: number;
  vram_total_mib?: number;
  kv_blocks_used?: number;
  kv_blocks_total?: number;
  prefix_cache_hit_rate?: number;
  vram_tier_hit_rate?: number;
  ram_tier_hit_rate?: number;
  nvme_reads?: number;
  ttft_ms_p50?: number;
  ttft_ms_p95?: number;
  loop_stop_events?: number;
  tc_dtype?: string;
  moe_tc_dtype?: string;
  kv_cache?: {
    blocks_used?: number;
    blocks_total?: number;
    utilization_pct?: number;
    vram_tier_hit_rate?: number;
    ram_tier_hit_rate?: number;
    nvme_reads?: number;
  };
  latency?: {
    decode_tok_per_sec?: number;
    decode_tok_s?: number;
    live_tok_per_sec?: number;
    prefill_tok_per_sec?: number;
    prefill_tok_s?: number;
    ttft_p50_ms?: number;
    ttft_ms_p50?: number;
    ttft_p95_ms?: number;
    ttft_ms_p95?: number;
  };
  tokens?: {
    cache_hit_ratio?: number;
    prefix_cache_hit_rate?: number;
    cached_total?: number;
    prompt_total?: number;
    generated_total?: number;
  };
  host_memory?: {
    available_mib?: number;
    total_mib?: number;
  };
  requests?: {
    active?: number;
    pending?: number;
    total?: number;
    error?: number;
    cancelled?: number;
  };
  recent_requests?: Array<{
    prompt_tokens?: number;
    completion_tokens?: number;
    cached_tokens?: number;
    ttft_ms?: number;
    decode_tps?: number;
  }>;
  runtime_profile?: {
    gpu_name?: string;
    vram_used_mib?: number;
    vram_total_mib?: number;
    weight_format?: string;
    moe_tc_dtype?: string;
    kv_format?: string;
    kv_total_mib?: number;
    fallback_reason?: string;
  };
  slots?: Array<{ active?: boolean; pos?: number; generated?: number }>;
  history?: Array<{ tok_per_sec?: number }>;
  advisor?: {
    reason?: string;
    throttle_local_concurrency?: boolean;
    trigger_microcompact_n0?: boolean;
    immediate_l4_loop_pause?: boolean;
  };
}

interface ParsedMetrics {
  model: string;
  backend: string;
  version: string;
  tcDtype: string;
  decodeTps: number;
  liveTps: number;
  displayTps: number;
  prefillTps: number;
  promptTotal: number;
  generatedTotal: number;
  cachedTotal: number;
  totalTokens: number;
  lastPromptTokens: number;
  lastCompletionTokens: number;
  lastCachedTokens: number;
  lastTtftMs: number;
  vramUsedMib: number;
  vramTotalMib: number;
  hasSeparateVramUsed: boolean;
  hostMemUsedMib: number;
  hostMemTotalMib: number;
  kvUsed: number;
  kvTotal: number;
  kvPct: number;
  prefixHitPct: number;
  ttftP50Ms: number;
  ttftP95Ms: number;
  activeSlots: number;
  maxSlots: number;
  reqTotal: number;
  reqError: number;
  gpuName: string;
  spark: number[];
  warnings: string[];
  tone: Tone;
}

type SocketState = "online" | "stale" | "offline";

function finiteNum(val: unknown, fallback = 0): number {
  const n = typeof val === "number" ? val : Number(val);
  return Number.isFinite(n) ? n : fallback;
}

function resolvePort(configPort: unknown): number {
  const envRaw = process.env.WARPGRID_PORT;
  if (envRaw !== undefined && envRaw.trim() !== "") {
    const parsed = Number.parseInt(envRaw.trim(), 10);
    if (Number.isInteger(parsed) && parsed >= 1 && parsed <= 65535) return parsed;
  }
  const cfgNum = finiteNum(configPort, 38471);
  if (Number.isInteger(cfgNum) && cfgNum >= 1 && cfgNum <= 65535) return cfgNum;
  return 38471;
}

function resolveHost(configHost: unknown): string {
  if (typeof configHost === "string") {
    const cleaned = configHost.trim();
    if (/^[A-Za-z0-9._-]+$/.test(cleaned)) return cleaned;
  }
  return "127.0.0.1";
}

function resolveRuntimeDir(): string {
  const xdg = process.env.XDG_RUNTIME_DIR?.trim();
  if (xdg && xdg.startsWith("/")) return xdg;
  const uid = typeof process.getuid === "function" ? process.getuid() : 1000;
  return `/run/user/${uid}`;
}

async function probeUnixSocket(sockPath: string, timeoutMs = 250): Promise<SocketState> {
  if (!existsSync(sockPath)) return "offline";
  return await new Promise<SocketState>((resolve) => {
    let settled = false;
    const done = (state: SocketState): void => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      sock.destroy();
      resolve(state);
    };
    const sock = createConnection({ path: sockPath });
    const timer = setTimeout(() => done("stale"), timeoutMs);
    sock.once("connect", () => done("online"));
    sock.once("error", () => done("stale"));
  });
}

async function fetchWarpGridStatus(url: string, timeoutMs = 1500): Promise<{ ok: true; data: WgRawStatus } | { ok: false; error: string }> {
  try {
    const resp = await fetch(url, {
      method: "GET",
      headers: { accept: "application/json" },
      signal: AbortSignal.timeout(timeoutMs),
    });
    if (!resp.ok) return { ok: false, error: `HTTP ${resp.status}` };
    const data = (await resp.json()) as WgRawStatus;
    if (typeof data !== "object" || data === null) return { ok: false, error: "invalid JSON" };
    return { ok: true, data };
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    return { ok: false, error: clip(msg || "unreachable", 80) };
  }
}

function downsampleSpark(values: number[], maxPoints = 24): number[] {
  if (values.length <= maxPoints) return values;
  const step = values.length / maxPoints;
  const out: number[] = [];
  for (let i = 0; i < maxPoints; i++) {
    const start = Math.floor(i * step);
    const end = Math.max(start + 1, Math.floor((i + 1) * step));
    let peak = 0;
    for (let j = start; j < end && j < values.length; j++) {
      const val = values[j] ?? 0;
      if (val > peak) peak = val;
    }
    out.push(Number(peak.toFixed(2)));
  }
  return out;
}

function parseMetrics(raw: WgRawStatus): ParsedMetrics {
  const kv = raw.kv_cache ?? {};
  const lat = raw.latency ?? {};
  const tok = raw.tokens ?? {};
  const rp = raw.runtime_profile ?? {};
  const req = raw.requests ?? {};

  const decodeTps = Math.max(0, finiteNum(lat.decode_tok_per_sec ?? lat.decode_tok_s ?? raw.decode_tps, 0));
  const liveTps = Math.max(0, finiteNum(lat.live_tok_per_sec, 0));
  const displayTps = liveTps > 0 ? liveTps : decodeTps;

  const promptTotal = Math.max(0, Math.round(finiteNum(tok.prompt_total, 0)));
  const generatedTotal = Math.max(0, Math.round(finiteNum(tok.generated_total, 0)));
  const cachedTotal = Math.max(0, Math.round(finiteNum(tok.cached_total, 0)));
  const totalTokens = promptTotal + generatedTotal;

  const recent0 = Array.isArray(raw.recent_requests) && raw.recent_requests.length > 0 ? raw.recent_requests[0] : undefined;
  const lastPromptTokens = Math.max(0, Math.round(finiteNum(recent0?.prompt_tokens, 0)));
  const lastCompletionTokens = Math.max(0, Math.round(finiteNum(recent0?.completion_tokens, 0)));
  const lastCachedTokens = Math.max(0, Math.round(finiteNum(recent0?.cached_tokens, 0)));
  const lastTtftMs = Math.max(0, finiteNum(recent0?.ttft_ms, 0));

  let prefillTps = Math.max(0, finiteNum(lat.prefill_tok_per_sec ?? lat.prefill_tok_s, 0));
  if (prefillTps <= 0 && lastTtftMs > 0 && lastPromptTokens > 0) {
    const uncached = lastPromptTokens > lastCachedTokens ? lastPromptTokens - lastCachedTokens : lastPromptTokens;
    prefillTps = uncached / (lastTtftMs / 1000);
  }

  const hostMemTotalMib = Math.max(0, finiteNum(raw.host_memory?.total_mib, 0));
  const hostMemAvailMib = Math.max(0, finiteNum(raw.host_memory?.available_mib, 0));
  const hostMemUsedMib = hostMemTotalMib > hostMemAvailMib ? hostMemTotalMib - hostMemAvailMib : 0;

  const hasSeparateVramUsed = raw.vram_used_mib !== undefined || rp.vram_used_mib !== undefined;
  const vramTotalMib = Math.max(0, finiteNum(raw.vram_total_mib ?? rp.vram_total_mib, 0));
  const vramUsedMib = Math.max(0, finiteNum(raw.vram_used_mib ?? rp.vram_used_mib ?? rp.vram_total_mib, 0));

  const kvUsed = Math.max(0, Math.round(finiteNum(kv.blocks_used ?? raw.kv_blocks_used, 0)));
  const kvTotal = Math.max(0, Math.round(finiteNum(kv.blocks_total ?? raw.kv_blocks_total, 0)));
  const kvPct = kvTotal > 0 ? (kvUsed * 100) / kvTotal : Math.max(0, finiteNum(kv.utilization_pct, 0));

  let prefixRaw = tok.cache_hit_ratio ?? tok.prefix_cache_hit_rate ?? raw.prefix_cache_hit_rate;
  if (prefixRaw === undefined && tok.cached_total !== undefined && tok.prompt_total !== undefined) {
    const promptTotal = finiteNum(tok.prompt_total, 0);
    prefixRaw = promptTotal > 0 ? finiteNum(tok.cached_total, 0) / promptTotal : 0;
  }
  const prefixVal = Math.max(0, finiteNum(prefixRaw, 0));
  const prefixHitPct = prefixVal <= 1 ? prefixVal * 100 : prefixVal;

  const ttftP50Ms = Math.max(0, finiteNum(lat.ttft_p50_ms ?? lat.ttft_ms_p50 ?? raw.ttft_ms_p50, 0));
  const ttftP95Ms = Math.max(0, finiteNum(lat.ttft_p95_ms ?? lat.ttft_ms_p95 ?? raw.ttft_ms_p95, 0));

  const slotsArr = Array.isArray(raw.slots) ? raw.slots : [];
  const activeFromSlots = slotsArr.filter((s) => s && s.active === true).length;
  const activeSlots = Math.max(activeFromSlots, Math.round(finiteNum(req.active, 0)));
  const maxSlots = Math.max(slotsArr.length, Math.round(finiteNum(raw.max_slots, 0)));
  const reqTotal = Math.max(0, Math.round(finiteNum(req.total, 0)));
  const reqError = Math.max(0, Math.round(finiteNum(req.error, 0)));

  const tcDtype = (raw.tc_dtype || rp.weight_format || "unknown").trim();
  const model = (raw.model || "WarpGrid").trim();
  const backend = (raw.backend || "cuda").trim();
  const version = (raw.version || "").trim();
  const gpuName = (rp.gpu_name || "").trim();

  const histRaw = Array.isArray(raw.history) ? raw.history : [];
  const recentHist = histRaw
    .slice(-120)
    .map((h) => finiteNum(h?.tok_per_sec, 0))
    .filter((n) => Number.isFinite(n) && n >= 0);
  const spark = downsampleSpark(recentHist, 24);

  const warnings: string[] = [];
  if (kvPct > 85) warnings.push(`KV cache ${kvPct.toFixed(0)}% (>85%): microcompact N0 recomendado`);
  const nvmeReads = Math.max(0, finiteNum(kv.nvme_reads ?? raw.nvme_reads, 0));
  if (nvmeReads > 0) warnings.push(`NVMe spill (${nvmeReads} leituras): limitar concorrência a 1`);
  const vramTierRaw = kv.vram_tier_hit_rate ?? raw.vram_tier_hit_rate;
  if (vramTierRaw !== undefined) {
    const vramTier = finiteNum(vramTierRaw, 1);
    const normTier = vramTier > 1 ? vramTier / 100 : vramTier;
    if (normTier < 0.7) warnings.push(`VRAM tier hit ${(normTier * 100).toFixed(0)}% (<70%): concorrência 1`);
  }
  const loopStops = Math.max(0, finiteNum(raw.loop_stop_events, 0));
  if (loopStops > 0) warnings.push(`Loop-stop acionado (${loopStops}x)`);
  if (raw.advisor?.reason && raw.advisor.reason.trim() !== "") {
    warnings.push(`Advisor: ${raw.advisor.reason.trim()}`);
  }
  if (rp.fallback_reason && rp.fallback_reason.trim() !== "") {
    warnings.push(`Fallback: ${rp.fallback_reason.trim()}`);
  }

  const tone: Tone = warnings.length > 0 || raw.advisor?.immediate_l4_loop_pause === true ? "warn" : "ok";

  return {
    model,
    backend,
    version,
    tcDtype,
    decodeTps,
    liveTps,
    displayTps,
    prefillTps,
    promptTotal,
    generatedTotal,
    cachedTotal,
    totalTokens,
    lastPromptTokens,
    lastCompletionTokens,
    lastCachedTokens,
    lastTtftMs,
    vramUsedMib,
    vramTotalMib,
    hasSeparateVramUsed,
    hostMemUsedMib,
    hostMemTotalMib,
    kvUsed,
    kvTotal,
    kvPct,
    prefixHitPct,
    ttftP50Ms,
    ttftP95Ms,
    activeSlots,
    maxSlots,
    reqTotal,
    reqError,
    gpuName,
    spark,
    warnings,
    tone,
  };
}

function fmtInt(n: number): string {
  return Math.max(0, Math.round(n)).toLocaleString("en-US");
}

function fmtTpsCompact(tps: number): string {
  return tps >= 100 ? String(Math.round(tps)) : tps.toFixed(1);
}

function fmtMs(ms: number): string {
  if (ms <= 0) return "-";
  if (ms >= 1000) return `${(ms / 1000).toFixed(1)}s`;
  return `${Math.round(ms)}ms`;
}

function fmtStatusChip(m: ParsedMetrics): string {
  const tpsStr = fmtTpsCompact(m.displayTps);
  const vramG = m.vramUsedMib > 0 ? (m.vramUsedMib / 1024).toFixed(1) : "";
  if (vramG !== "") {
    const full = `${tpsStr}t/s ${vramG}G`;
    if (full.length <= 12) return full;
  }
  const short = `WG ${tpsStr}t/s`;
  if (short.length <= 12) return short;
  return "WG ON";
}

function fmtBeltLabel(m: ParsedMetrics): string {
  const tpsStr = fmtTpsCompact(m.displayTps);
  const label = `WG ${tpsStr}t/s`;
  return label.length <= 12 ? label : "WG ON";
}

function socketUi(state: SocketState): { label: string; tone: Tone; icon: Icon } {
  if (state === "online") return { label: "ONLINE", tone: "ok", icon: "check" };
  if (state === "stale") return { label: "STALE", tone: "warn", icon: "warn" };
  return { label: "OFFLINE", tone: "muted", icon: "x" };
}

run(async (t) => {
  const port = resolvePort(t.config.port);
  const host = resolveHost(t.config.host);
  const baseUrl = `http://${host}:${port}`;
  const statusUrl = `${baseUrl}/status`;
  const dashboardUrl = `${baseUrl}/dashboard`;

  const runtimeDir = resolveRuntimeDir();
  const makoDaemonSock = `${runtimeDir}/mako/daemon.sock`;
  const makoCollieSock = `${runtimeDir}/mako/collie.sock`;

  const [wgRes, daemonState, collieState] = await Promise.all([
    fetchWarpGridStatus(statusUrl, 1500),
    probeUnixSocket(makoDaemonSock),
    probeUnixSocket(makoCollieSock),
  ]);

  t.asOf(now());
  t.fresh("30s");

  const daemonUi = socketUi(daemonState);
  const collieUi = socketUi(collieState);

  if (!wgRes.ok) {
    t.dashboard({ label: "WarpGrid", icon: "machine", badge: "OFF", tone: "muted" });
    t.status({ text: "WG OFF", icon: "machine", tone: "muted" });
    t.belt({ label: "WG OFF", icon: "machine", tone: "muted", intent: "refresh" });

    const view: Node[] = [
      v.card(
        [
          v.bar([
            v.chip("OFFLINE", { tone: "warn", icon: "warn" }),
            v.chip(`${host}:${port}`, { tone: "muted", icon: "machine" }),
            v.button({ label: "Atualizar", intent: "refresh", icon: "refresh", tone: "accent" }),
          ]),
          v.para(`WarpGrid não respondeu em ${statusUrl} (${wgRes.error}).`),
          v.line("Inicie com: mako-qwen up   ou   mako-qwen"),
        ],
        { tone: "warn" },
      ),
      v.group(
        [
          v.row("mako-daemon", { end: daemonUi.label, tone: daemonUi.tone, icon: daemonUi.icon }, [
            v.para(clip(makoDaemonSock, 120)),
          ]),
          v.row("MAKO Collie", { end: collieUi.label, tone: collieUi.tone, icon: collieUi.icon }, [
            v.para(clip(makoCollieSock, 120)),
          ]),
          v.row("Dashboard Web", { href: dashboardUrl, end: "URL", icon: "link" }, [v.para(dashboardUrl)]),
        ],
        { label: "Serviços MAKO", fold: "open" },
      ),
    ];

    t.session({
      name: "WarpGrid + MAKO",
      icon: "machine",
      tone: "warn",
      subtitle: clip(`OFFLINE em ${host}:${port} · daemon ${daemonUi.label} · collie ${collieUi.label}`, 120),
      badge: { text: "OFFLINE" },
      actions: [{ id: "refresh", label: "Atualizar", intent: "refresh", icon: "refresh" }],
      view,
    });
    return;
  }

  const m = parseMetrics(wgRes.data);
  const tpsBadge = `${fmtTpsCompact(m.displayTps)} t/s`;
  const vramUsedG = (m.vramUsedMib / 1024).toFixed(1);
  const vramEnd =
    m.hasSeparateVramUsed && m.vramTotalMib > 0
      ? `${Math.round(m.vramUsedMib)}/${Math.round(m.vramTotalMib)} MiB`
      : m.vramUsedMib > 0
        ? `${Math.round(m.vramUsedMib)} MiB (${vramUsedG}G)`
        : "-";

  t.dashboard({
    label: "WarpGrid",
    icon: "machine",
    badge: tpsBadge.slice(0, 12),
    tone: m.tone,
  });
  t.status({
    text: fmtStatusChip(m),
    icon: "machine",
    tone: m.tone,
  });
  t.belt({
    label: fmtBeltLabel(m),
    icon: "machine",
    tone: m.tone,
    badge: m.activeSlots > 0 ? m.activeSlots : undefined,
    intent: "refresh",
  });

  const heroKids: Node[] = [
    v.bar([
      v.chip("ONLINE", { tone: "ok", icon: "check" }),
      v.chip(clip(m.backend.toUpperCase(), 16), { tone: "plain", icon: "machine" }),
      v.chip(m.activeSlots > 0 ? `${m.activeSlots}/${m.maxSlots} ativo` : `0/${m.maxSlots} idle`, {
        tone: m.activeSlots > 0 ? "accent" : "muted",
      }),
      v.button({ label: "Atualizar", intent: "refresh", icon: "refresh", tone: "accent" }),
    ]),
    v.number(fmtTpsCompact(m.displayTps), {
      label: m.liveTps > 0 ? "Decode ao vivo" : "Decode médio",
      unit: "tok/s",
      tone: m.tone,
    }),
  ];

  if (m.spark.length >= 2) {
    heroKids.push(v.spark(m.spark, { label: "Histórico tok/s (10 min)", tone: m.tone }));
  }

  if (m.hasSeparateVramUsed && m.vramTotalMib > 0) {
    const vramPct = Math.min(100, (m.vramUsedMib * 100) / m.vramTotalMib);
    heroKids.push(
      v.meter({
        value: Math.round(m.vramUsedMib),
        max: Math.round(m.vramTotalMib),
        label: clip(`VRAM ${Math.round(m.vramUsedMib)}/${Math.round(m.vramTotalMib)} MiB (${vramPct.toFixed(0)}%)`, 40),
        tone: vramPct >= 95 ? "warn" : "ok",
      }),
    );
  }

  if (m.kvTotal > 0) {
    heroKids.push(
      v.meter({
        value: m.kvUsed,
        max: m.kvTotal,
        label: clip(`KV Cache ${m.kvUsed}/${m.kvTotal} (${m.kvPct.toFixed(0)}%)`, 40),
        tone: m.kvPct > 85 ? "warn" : "ok",
      }),
    );
  }

  const slotSummary =
    m.reqError > 0
      ? `${m.activeSlots}/${m.maxSlots} · ${m.reqTotal}r (${m.reqError} err)`
      : `${m.activeSlots}/${m.maxSlots} · ${m.reqTotal} req`;

  const prefillEnd =
    m.prefillTps > 0
      ? `${fmtInt(m.promptTotal)} · ${m.prefillTps.toFixed(1)} t/s`
      : `${fmtInt(m.promptTotal)} tok`;
  const decodeEnd = `${fmtInt(m.generatedTotal)} · ${m.decodeTps.toFixed(1)} t/s`;
  const cacheTotalEnd = `${fmtInt(m.cachedTotal)} (${m.prefixHitPct.toFixed(0)}%) · ${fmtInt(m.totalTokens)}`;

  const telemetryRows: Node[] = [
    v.row("Modelo", { end: clip(m.model, 24), icon: "machine" }),
    v.row("Quant / Dtype", { end: clip(m.tcDtype, 24), icon: "tag" }),
    v.row("Prefill (Prompt)", { end: clip(prefillEnd, 24), icon: "play" }),
    v.row("Decode (Gerado)", { end: clip(decodeEnd, 24), icon: "play" }),
    v.row("Cache / Total", { end: clip(cacheTotalEnd, 24), icon: "check" }),
    v.row("Decode / Live", { end: clip(`${m.decodeTps.toFixed(1)} / ${m.liveTps.toFixed(1)} t/s`, 24), icon: "play" }),
    v.row("VRAM", { end: clip(vramEnd, 24), icon: "info" }),
    v.row("KV Cache", { end: clip(`${m.kvUsed}/${m.kvTotal} (${m.kvPct.toFixed(0)}%)`, 24), icon: "archive" }),
    v.row("Prefix Cache Hit", { end: `${m.prefixHitPct.toFixed(1)}%`, icon: "check" }),
    v.row("TTFT p50 / p95", { end: clip(`${fmtMs(m.ttftP50Ms)} / ${fmtMs(m.ttftP95Ms)}`, 24), icon: "clock" }),
    v.row("Slots / Requisições", { end: clip(slotSummary, 24), icon: "terminal" }),
  ];

  if (m.lastPromptTokens > 0 || m.lastCompletionTokens > 0) {
    telemetryRows.splice(
      5,
      0,
      v.row("Última Req (In/Out)", {
        end: clip(`${fmtInt(m.lastPromptTokens)} / ${fmtInt(m.lastCompletionTokens)}`, 24),
        icon: "clock",
      }),
    );
  }

  if (m.hostMemTotalMib > 0) {
    const usedG = (m.hostMemUsedMib / 1024).toFixed(1);
    const totalG = (m.hostMemTotalMib / 1024).toFixed(1);
    telemetryRows.push(v.row("RAM Host", { end: clip(`${usedG}/${totalG} GiB`, 24), icon: "info" }));
  }

  if (m.gpuName !== "") {
    telemetryRows.push(v.row("GPU", { end: clip(m.gpuName, 24), icon: "info" }));
  }

  const advisorRows: Node[] =
    m.warnings.length === 0
      ? [v.row("Sem alertas do Advisor", { end: "OK", tone: "ok", icon: "check" })]
      : m.warnings.slice(0, 6).map((w) => v.row(clip(w, 120), { tone: "warn", icon: "warn" }));

  const serviceRows: Node[] = [
    v.row("mako-daemon", { end: daemonUi.label, tone: daemonUi.tone, icon: daemonUi.icon }, [
      v.para(clip(makoDaemonSock, 120)),
    ]),
    v.row("MAKO Collie", { end: collieUi.label, tone: collieUi.tone, icon: collieUi.icon }, [
      v.para(clip(makoCollieSock, 120)),
    ]),
    v.row("Dashboard Web", { href: dashboardUrl, end: "Abrir", icon: "link" }, [v.para(dashboardUrl)]),
  ];

  t.session({
    name: "WarpGrid + MAKO",
    icon: "machine",
    tone: m.tone,
    subtitle: clip(`${m.model} · ${m.tcDtype} · ${vramUsedG} GiB VRAM`, 120),
    badge: { text: tpsBadge.slice(0, 12) },
    actions: [{ id: "refresh", label: "Atualizar", intent: "refresh", icon: "refresh" }],
    view: [
      v.card(heroKids, { tone: m.tone }),
      v.group(telemetryRows, { label: "Telemetria WarpGrid", fold: "open" }),
      v.group(advisorRows, { label: "Advisor", fold: "open" }),
      v.group(serviceRows, { label: "Serviços MAKO", fold: "open" }),
    ],
  });
});
