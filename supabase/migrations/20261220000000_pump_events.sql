-- สถานะระบบปั๊มของบ่อ pre (firmware 1.9.2 ขึ้นไป): หนึ่งแถวต่อการเปลี่ยนสถานะหนึ่งครั้ง
-- แถวแรกหลังบอร์ดบูตคือสถานะตอนบูต จึงอาจซ้ำกับแถวก่อนหน้าได้
-- รันซ้ำได้
begin;

create table if not exists public.pump_events (
  event_id   bigint generated always as identity primary key,
  station_id int not null references public.station (station_id),
  event_at   timestamptz not null,                       -- เวลาจริง ไม่ปัดเป็นช่อง 10 นาที
  timer      smallint not null check (timer in (0, 1)),    -- 1 = หน้าสัมผัสปิด
  magnetic   smallint not null check (magnetic in (0, 1)), -- 1 = หน้าสัมผัสปิด
  relay_cut  boolean not null,                           -- true = บอร์ดสั่งตัดไฟระบบปั๊ม
  -- กันข้อมูลซ้ำเมื่อบอร์ดส่งใหม่ และเป็น index สำหรับดูย้อนหลังรายสถานี
  unique (station_id, event_at)
);

-- ยังไม่มี policy จึงอ่านผ่าน Data API ไม่ได้ ต้องเพิ่มเองเมื่อจะแสดงบนเว็บ
alter table public.pump_events enable row level security;
revoke all on public.pump_events from anon, authenticated;
grant select, insert, update, delete on public.pump_events to service_role;

create or replace function public.ingest_pump_events(
  p_token_hash  text,
  p_device_type text,
  p_events      jsonb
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

  insert into public.pump_events (station_id, event_at, timer, magnetic, relay_cut)
  select v_station_id, e.event_at, e.timer, e.magnetic, e.relay_cut
  from jsonb_to_recordset(p_events)
    as e(event_at timestamptz, timer smallint, magnetic smallint, relay_cut boolean)
  on conflict (station_id, event_at) do nothing;

  return 'ok';
end;
$$;

revoke all on function public.ingest_pump_events(text, text, jsonb) from public, anon, authenticated;
grant execute on function public.ingest_pump_events(text, text, jsonb) to service_role;

commit;
