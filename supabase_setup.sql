-- =====================================================================
-- Smart Pet Feeder — Supabase setup
-- Run this in your Supabase project: Dashboard -> SQL Editor -> New query
-- =====================================================================

-- 1. Events table (every feed + warning + heartbeat is one row)
create table if not exists public.events (
  id           bigserial primary key,
  device_id    text not null,
  created_at   timestamptz not null default now(),
  type         smallint not null,
  duration_ms  integer,
  portions     smallint,
  distance_cm  real,
  level        text
);

comment on column public.events.type is
  '0=manual, 1=schedule, 2=api, 3=web, 4=low-food warning, 5=daily-cap reached, 99=test heartbeat';

create index if not exists events_device_created_idx
  on public.events (device_id, created_at desc);

create index if not exists events_type_idx on public.events (type);

-- 2. Remote command queue table (for cloud -> feeder control)
create table if not exists public.commands (
  id           bigserial primary key,
  device_id    text not null,
  created_at   timestamptz not null default now(),
  action       text not null,     -- dispense | reboot
  payload      jsonb,             -- e.g. {"portions":2}
  status       text not null default 'pending', -- pending | done | failed
  result       text,
  processed_at timestamptz
);

create index if not exists commands_device_status_idx
  on public.commands (device_id, status, created_at asc);

-- 3. Row-Level Security so the anon key can write/read these tables
alter table public.events enable row level security;
alter table public.commands enable row level security;

drop policy if exists "anon insert events" on public.events;
create policy "anon insert events"
  on public.events for insert
  to anon
  with check (true);

drop policy if exists "anon read events" on public.events;
create policy "anon read events"
  on public.events for select
  to anon
  using (true);

drop policy if exists "anon read commands" on public.commands;
create policy "anon read commands"
  on public.commands for select
  to anon
  using (true);

drop policy if exists "anon update commands" on public.commands;
create policy "anon update commands"
  on public.commands for update
  to anon
  using (true)
  with check (true);

drop policy if exists "anon insert commands" on public.commands;
create policy "anon insert commands"
  on public.commands for insert
  to anon
  with check (true);

-- 4. Helpful views
-- Daily portion totals per device for the last 30 days
create or replace view public.daily_portions as
select device_id,
       (created_at at time zone 'UTC')::date as day,
       count(*)::int                          as feed_count,
       coalesce(sum(portions), count(*))::int as portions_count
  from public.events
 where type between 0 and 3
   and created_at > now() - interval '30 days'
 group by 1, 2
 order by 1, 2 desc;

-- Latest event per device
create or replace view public.latest_event as
select distinct on (device_id) *
  from public.events
 order by device_id, created_at desc;

-- =====================================================================
-- After running this, copy:
--   1) Project URL  (Settings -> API -> Project URL)
--   2) anon key     (Settings -> API -> anon / public)
-- into the feeder web UI: Settings tab -> Cloud (Supabase) section.
-- =====================================================================
