-- เก็บเวอร์ชันเฟิร์มแวร์ล่าสุดและเวลาที่บอร์ดส่งข้อมูลล่าสุดของแต่ละสถานี (firmware 1.8.7 ขึ้นไปส่ง "version")
-- รันซ้ำได้: ถ้าเพิ่มคอลัมน์ผ่าน Table Editor ไว้แล้วจะข้ามไป
begin;

alter table public.station add column if not exists firmware_version varchar(20);
alter table public.station add column if not exists last_seen timestamptz;

-- เพิ่ม p_version แบบมีค่าเริ่มต้น: Edge Function ตัวเดิมที่ยังส่งแค่ 5 ค่าก็ยังเรียกได้ระหว่างรอ deploy
drop function if exists public.ingest_measurement(text, text, timestamptz, numeric, numeric);

create function public.ingest_measurement(
  p_token_hash  text,
  p_device_type text,
  p_measured_at timestamptz,
  p_ph          numeric,
  p_do          numeric,
  p_version     text default null
) returns text
language plpgsql
security invoker
set search_path = ''
as $$
declare
  v_station_id  int;
  v_device_type text;
begin
  select s.station_id, s.device_type into v_station_id, v_device_type
  from public.station_credential c
  join public.station s on s.station_id = c.station_id
  where c.token_hash = p_token_hash;

  if not found then return 'unauthorized'; end if;
  if v_device_type <> p_device_type then return 'wrong_device_type'; end if;

  -- อัปเดตทุกครั้งที่ส่งผ่าน รวมถึงตอนส่งซ้ำ เพราะแปลว่าบอร์ดยังทำงานอยู่
  -- บอร์ดรุ่นก่อน 1.8.7 ไม่ส่ง version จึงเก็บค่าเดิมไว้
  update public.station
  set last_seen        = now(),
      firmware_version = coalesce(p_version, firmware_version)
  where station_id = v_station_id;

  insert into public.measurement_data (station_id, measured_at, ph_value, do_value)
  values (v_station_id, p_measured_at, p_ph, p_do)
  on conflict (station_id, measured_at) do nothing;

  if found then return 'inserted'; end if;
  return 'duplicate';
end;
$$;

revoke all on function public.ingest_measurement(text, text, timestamptz, numeric, numeric, text)
  from public, anon, authenticated;
grant execute on function public.ingest_measurement(text, text, timestamptz, numeric, numeric, text)
  to service_role;

commit;
