// รับค่า pH/DO จาก ESP32 แล้วบันทึกลง measurement_data
//   POST /functions/v1/ingest
//   header: x-device-token: <ThingsBoard access token ของบอร์ด>
//   body:   {"ts": <epoch ms>, "device_type": "pre"|"post", "ph": 7.1, "do": 5.2, "version": "1.8.7"}
// ต้องปิด "Verify JWT" ของฟังก์ชันนี้ เพราะบอร์ดยืนยันตัวตนด้วย x-device-token แทน

const SLOT_MS = 600_000; // ตรงกับ TELEMETRY_INTERVAL_SECONDS ใน firmware
const MAX_AGE_MS = 24 * 3600_000;
const MAX_FUTURE_MS = 5 * 60_000;
const MAX_BODY = 1024;

type Reading = {
  ts: number;
  device_type: string;
  ph: number | null;
  do: number | null;
  version: string | null;
};
type Save = (tokenHash: string, r: Reading) => Promise<string>;

const reply = (status: number, result: string) => Response.json({ result }, { status });

const inRange = (v: unknown, max: number) =>
  v === null || (typeof v === "number" && Number.isFinite(v) && v >= 0 && v <= max);

// version ผิดรูปแบบไม่ปฏิเสธทั้งคำขอ เพราะบอร์ดไม่ส่งซ้ำเมื่อได้ 4xx และค่าวัดรอบนั้นจะหาย
const cleanVersion = (v: unknown) =>
  typeof v === "string" && /^[0-9A-Za-z.+-]{1,20}$/.test(v) ? v : null;

export function parseReading(raw: string, now: number): Reading | string {
  let b;
  try {
    b = JSON.parse(raw);
  } catch {
    return "invalid_json";
  }
  if (typeof b !== "object" || b === null || Array.isArray(b)) return "invalid_json";
  const { ts, device_type, ph = null, do: doValue = null, version } = b;
  if (!Number.isInteger(ts) || ts % SLOT_MS !== 0) return "invalid_ts";
  if (ts > now + MAX_FUTURE_MS || ts < now - MAX_AGE_MS) return "ts_out_of_range";
  if (device_type !== "pre" && device_type !== "post") return "invalid_device_type";
  if (!inRange(ph, 14)) return "invalid_ph";
  if (!inRange(doValue, 20)) return "invalid_do";
  if (ph === null && doValue === null) return "no_values";
  return { ts, device_type, ph, do: doValue, version: cleanVersion(version) };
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
  const r = parseReading(raw, now);
  if (typeof r === "string") return reply(400, r);

  let result: string;
  try {
    result = await save(await sha256Hex(token), r);
  } catch (e) {
    console.error("save failed:", e instanceof Error ? e.message : e);
    return reply(503, "database_unavailable");
  }
  switch (result) {
    case "inserted":
      return reply(201, result);
    case "duplicate":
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
    handle(req, async (hash, r) => {
      const res = await fetch(`${env("SUPABASE_URL")}/rest/v1/rpc/ingest_measurement`, {
        method: "POST",
        headers: adminHeaders(env),
        signal: AbortSignal.timeout(5000),
        body: JSON.stringify({
          p_token_hash: hash,
          p_device_type: r.device_type,
          p_measured_at: new Date(r.ts).toISOString(),
          p_ph: r.ph,
          p_do: r.do,
          p_version: r.version,
        }),
      });
      if (!res.ok) throw new Error(`rpc ${res.status}: ${await res.text()}`);
      return await res.json();
    })
  );
}
