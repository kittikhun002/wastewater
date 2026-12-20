// รับสถานะ timer / magnetic / relay ของบ่อ pre แล้วบันทึกลง pump_events
//   POST /functions/v1/ingest-pump
//   header: x-device-token: <ThingsBoard access token ของบอร์ด>
//   body:   {"device_type": "pre", "events": [{"ts": <epoch ms>, "timer": 0|1, "magnetic": 0|1, "relay_cut": false}]}
// ต้องปิด "Verify JWT" ของฟังก์ชันนี้ เพราะบอร์ดยืนยันตัวตนด้วย x-device-token แทน

const MAX_AGE_MS = 7 * 24 * 3600_000; // บอร์ดเก็บรายการไว้ส่งทีหลังได้เมื่อเน็ตหลุด
const MAX_FUTURE_MS = 5 * 60_000;
const MAX_BODY = 8192;
const MAX_EVENTS = 50;

type PumpEvent = { event_at: string; timer: number; magnetic: number; relay_cut: boolean };
type Batch = { device_type: string; events: PumpEvent[] };
type Save = (tokenHash: string, b: Batch) => Promise<string>;

const reply = (status: number, result: string) => Response.json({ result }, { status });

const isBit = (v: unknown) => v === 0 || v === 1;

export function parseBatch(raw: string, now: number): Batch | string {
  let b;
  try {
    b = JSON.parse(raw);
  } catch {
    return "invalid_json";
  }
  if (typeof b !== "object" || b === null || Array.isArray(b)) return "invalid_json";
  if (b.device_type !== "pre") return "invalid_device_type"; // บ่อ post ไม่มีสัญญาณปั๊ม
  if (!Array.isArray(b.events) || b.events.length === 0 || b.events.length > MAX_EVENTS) {
    return "invalid_events";
  }
  // ข้ามเฉพาะรายการที่ผิด ไม่ให้รายการเดียวทำให้ทั้งชุดหาย
  const events: PumpEvent[] = [];
  for (const e of b.events) {
    if (typeof e !== "object" || e === null) continue;
    if (!Number.isInteger(e.ts) || e.ts > now + MAX_FUTURE_MS || e.ts < now - MAX_AGE_MS) continue;
    if (!isBit(e.timer) || !isBit(e.magnetic) || typeof e.relay_cut !== "boolean") continue;
    events.push({
      event_at: new Date(e.ts).toISOString(),
      timer: e.timer,
      magnetic: e.magnetic,
      relay_cut: e.relay_cut,
    });
  }
  if (events.length === 0) return "no_valid_events";
  return { device_type: b.device_type, events };
}

async function sha256Hex(s: string): Promise<string> {
  const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(s));
  return [...new Uint8Array(d)].map((x) => x.toString(16).padStart(2, "0")).join("");
}

export async function handle(req: Request, save: Save, now = Date.now()): Promise<Response> {
  if (req.method !== "POST") return reply(405, "method_not_allowed");
  const token = req.headers.get("x-device-token") ?? "";
  if (token.length < 5 || token.length > 64) return reply(401, "unauthorized");
  const raw = await req.text();
  if (raw.length > MAX_BODY) return reply(413, "too_large");
  const b = parseBatch(raw, now);
  if (typeof b === "string") return reply(400, b);

  let result: string;
  try {
    result = await save(await sha256Hex(token), b);
  } catch (e) {
    console.error("save failed:", e instanceof Error ? e.message : e);
    return reply(503, "database_unavailable");
  }
  switch (result) {
    case "ok":
      return reply(200, result);
    case "unauthorized":
      return reply(401, result);
    case "wrong_device_type":
      return reply(422, result);
    default:
      return reply(500, "unexpected_result");
  }
}

// โปรเจกต์ใหม่ใช้ SUPABASE_SECRET_KEYS (JSON) ส่วนแบบเดิมใช้ SUPABASE_SERVICE_ROLE_KEY
// ทั้งสองตัว Supabase ใส่ให้เอง ไม่ต้องตั้งค่า
function adminHeaders(env: (k: string) => string | undefined): Record<string, string> {
  const keys = env("SUPABASE_SECRET_KEYS");
  const key = (keys && JSON.parse(keys).default) || env("SUPABASE_SERVICE_ROLE_KEY");
  if (!key) throw new Error("no Supabase admin key in environment");
  const h: Record<string, string> = { apikey: key, "content-type": "application/json" };
  if (!key.startsWith("sb_")) h.authorization = `Bearer ${key}`; // key แบบเดิมเป็น JWT
  return h;
}

// deno-lint-ignore no-explicit-any
const deno = (globalThis as any).Deno;
if (deno) {
  const env = (k: string) => deno.env.get(k);
  deno.serve((req: Request) =>
    handle(req, async (hash, b) => {
      const res = await fetch(`${env("SUPABASE_URL")}/rest/v1/rpc/ingest_pump_events`, {
        method: "POST",
        headers: adminHeaders(env),
        signal: AbortSignal.timeout(5000),
        body: JSON.stringify({
          p_token_hash: hash,
          p_device_type: b.device_type,
          p_events: b.events,
        }),
      });
      if (!res.ok) throw new Error(`rpc ${res.status}: ${await res.text()}`);
      return await res.json();
    })
  );
}
