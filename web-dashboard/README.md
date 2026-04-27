# Pet Feeder Web Dashboard

Beginner-friendly Next.js dashboard for your ESP32 feeder using Supabase as a command/event mailbox.

## Features

- Feed now button (queues a `commands` row with `action = dispense`)
- Portion setting (1-10)
- Recent events table from `public.events`
- Device ID selector (`petfeeder-0000` by default)

## 1) Prerequisites

- Supabase project with `supabase_setup.sql` already applied
- ESP32 feeder online and connected to the same Supabase project

## 2) Environment setup

Create `web-dashboard/.env.local` from `.env.example`:

```bash
cp .env.example .env.local
```

Then fill:

- `NEXT_PUBLIC_SUPABASE_URL`
- `NEXT_PUBLIC_SUPABASE_ANON_KEY`

## 3) Run locally

```bash
npm install
npm run dev
```

Open [http://localhost:3000](http://localhost:3000).

## 4) Use with your feeder

1. Enter your feeder `device_id` (usually `petfeeder-0000`)
2. Click **Feed Now** to queue a cloud command
3. Use **Refresh** to reload recent events

## 5) Deploy to Vercel (click-by-click)

1. Push `web-dashboard` to GitHub (same repo is fine)
2. Go to [Vercel](https://vercel.com) and click **Add New Project**
3. Import your repository
4. Set root directory to `web-dashboard`
5. Add environment variables:
   - `NEXT_PUBLIC_SUPABASE_URL`
   - `NEXT_PUBLIC_SUPABASE_ANON_KEY`
6. Click **Deploy**
7. Open your Vercel URL and test **Feed Now**
