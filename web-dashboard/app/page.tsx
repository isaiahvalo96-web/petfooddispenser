"use client";

import { useEffect, useMemo, useState } from "react";
import { requireSupabase, supabase } from "@/lib/supabase";

type EventRow = {
  id: number;
  created_at: string;
  type: number;
  duration_ms: number | null;
  portions: number | null;
  level: string | null;
  distance_cm: number | null;
};

const TYPE_LABEL: Record<number, string> = {
  0: "Manual",
  1: "Schedule",
  2: "API",
  3: "Web",
  4: "Low Food Warning",
  5: "Daily Cap Reached",
  98: "Sensor Telemetry",
  99: "Heartbeat Test",
};

type TabId = "home" | "stats" | "settings";

export default function Home() {
  const [deviceId, setDeviceId] = useState("petfeeder-0000");
  const [portion, setPortion] = useState(1);
  const [events, setEvents] = useState<EventRow[]>([]);
  const [busy, setBusy] = useState(false);
  const [status, setStatus] = useState("Ready");
  const [error, setError] = useState<string | null>(null);
  const [activeTab, setActiveTab] = useState<TabId>("home");

  const envMissing = !supabase;

  async function loadEvents() {
    try {
      setError(null);
      const client = requireSupabase();
      const { data, error: fetchError } = await client
        .from("events")
        .select("id,created_at,type,duration_ms,portions,level,distance_cm")
        .eq("device_id", deviceId)
        .order("created_at", { ascending: false })
        .limit(15);

      if (fetchError) throw fetchError;
      setEvents((data ?? []) as EventRow[]);
      setStatus("Recent events loaded.");
    } catch (err) {
      setError((err as Error).message);
      setStatus("Failed to load events.");
    }
  }

  async function sendFeedNow() {
    try {
      setBusy(true);
      setError(null);
      const client = requireSupabase();
      const { error: insertError } = await client.from("commands").insert({
        device_id: deviceId,
        action: "dispense",
        payload: { portions: portion },
        status: "pending",
      });
      if (insertError) throw insertError;
      setStatus(`Feed command queued for ${portion} portion(s).`);
      await loadEvents();
    } catch (err) {
      setError((err as Error).message);
      setStatus("Failed to queue feed command.");
    } finally {
      setBusy(false);
    }
  }

  async function savePortionCommand() {
    try {
      setBusy(true);
      setError(null);
      const client = requireSupabase();
      const { error: insertError } = await client.from("commands").insert({
        device_id: deviceId,
        action: "dispense",
        payload: { portions: portion, note: "portion preset test" },
        status: "pending",
      });
      if (insertError) throw insertError;
      setStatus(
        `Portion preference set to ${portion}. (Stored as command payload)`
      );
    } catch (err) {
      setError((err as Error).message);
      setStatus("Failed to save portion setting.");
    } finally {
      setBusy(false);
    }
  }

  useEffect(() => {
    if (!envMissing) {
      loadEvents().catch(() => undefined);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [deviceId, envMissing]);

  useEffect(() => {
    if (envMissing) return;
    const timer = setInterval(() => {
      loadEvents().catch(() => undefined);
    }, 5000);
    return () => clearInterval(timer);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [deviceId, envMissing]);

  const summary = useMemo(() => {
    if (!events.length) return "No recent events yet.";
    const latest = events[0];
    const label = TYPE_LABEL[latest.type] ?? `Type ${latest.type}`;
    return `Last event: ${label} at ${new Date(
      latest.created_at
    ).toLocaleString()}`;
  }, [events]);

  const recentFeeds = useMemo(
    () => events.filter((event) => event.type >= 0 && event.type <= 3),
    [events]
  );

  const totalPortions = useMemo(
    () => recentFeeds.reduce((sum, event) => sum + (event.portions ?? 1), 0),
    [recentFeeds]
  );

  const telemetryEvents = useMemo(
    () => events.filter((event) => event.distance_cm !== null),
    [events]
  );

  const latestTelemetry = telemetryEvents[0];

  return (
    <main className="mx-auto min-h-screen w-full max-w-5xl px-4 pb-28 pt-6 md:px-8 md:pt-10">
      <section className="rounded-3xl border border-white/20 bg-slate-900/50 p-6 shadow-2xl shadow-black/30 backdrop-blur">
        <p className="text-xs uppercase tracking-[0.22em] text-sky-300">
          Smart Pet Feeder
        </p>
        <h1 className="mt-2 text-3xl font-bold text-slate-100 md:text-4xl">
          Cloud Dashboard
        </h1>
        <p className="mt-2 text-sm text-slate-300">
          ESP32-style layout with Supabase command and event sync.
        </p>
      </section>

      {envMissing ? (
        <section className="mt-4 rounded-2xl border border-red-400/40 bg-red-500/15 p-4 text-sm text-red-100">
          Missing <code>NEXT_PUBLIC_SUPABASE_URL</code> or{" "}
          <code>NEXT_PUBLIC_SUPABASE_ANON_KEY</code> in{" "}
          <code>web-dashboard/.env.local</code>.
        </section>
      ) : null}

      <section className="mt-5 rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
        <div className="grid gap-4 md:grid-cols-3">
          <label className="control-group">
            <span className="label">Device ID</span>
            <input
              value={deviceId}
              onChange={(e) => setDeviceId(e.target.value)}
              placeholder="petfeeder-0000"
            />
          </label>
          <label className="control-group">
            <span className="label">Portion (1-10)</span>
            <input
              type="number"
              min={1}
              max={10}
              value={portion}
              onChange={(e) =>
                setPortion(Math.max(1, Math.min(10, Number(e.target.value) || 1)))
              }
            />
          </label>
          <div className="flex items-end gap-2">
            <button disabled={busy || envMissing} onClick={sendFeedNow}>
              Feed Now
            </button>
            <button
              className="btn-ghost"
              disabled={busy || envMissing}
              onClick={savePortionCommand}
            >
              Save Portion
            </button>
            <button
              className="btn-ghost"
              disabled={busy || envMissing}
              onClick={loadEvents}
            >
              Refresh
            </button>
          </div>
        </div>
      </section>

      <section className="mt-4 rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
        <p className="text-sm text-slate-200">{status}</p>
        <p className="mt-1 text-sm text-slate-400">{summary}</p>
        {error ? <p className="mt-2 text-sm text-red-300">{error}</p> : null}
      </section>

      {activeTab === "home" ? (
        <section className="mt-5 rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
          <h2 className="text-lg font-semibold text-slate-100">Recent Events</h2>
          <div className="mt-3 overflow-x-auto">
            <table className="min-w-full text-sm text-slate-200">
              <thead>
                <tr className="border-b border-slate-700 text-left text-slate-400">
                  <th className="py-2 pr-4">Time</th>
                  <th className="py-2 pr-4">Type</th>
                  <th className="py-2 pr-4">Portions</th>
                  <th className="py-2 pr-4">Duration (ms)</th>
                  <th className="py-2 pr-4">Distance (cm)</th>
                  <th className="py-2 pr-4">Level</th>
                </tr>
              </thead>
              <tbody>
                {events.length === 0 ? (
                  <tr>
                    <td className="py-3 text-slate-400" colSpan={6}>
                      No events yet for this device.
                    </td>
                  </tr>
                ) : (
                  events.map((event) => (
                    <tr key={event.id} className="border-b border-slate-800">
                      <td className="py-2 pr-4">
                        {new Date(event.created_at).toLocaleString()}
                      </td>
                      <td className="py-2 pr-4">
                        {TYPE_LABEL[event.type] ?? `Type ${event.type}`}
                      </td>
                      <td className="py-2 pr-4">{event.portions ?? "-"}</td>
                      <td className="py-2 pr-4">{event.duration_ms ?? "-"}</td>
                      <td className="py-2 pr-4">{event.distance_cm ?? "-"}</td>
                      <td className="py-2 pr-4">{event.level ?? "-"}</td>
                    </tr>
                  ))
                )}
              </tbody>
            </table>
          </div>
        </section>
      ) : null}

      {activeTab === "stats" ? (
        <section className="mt-5 grid gap-4 md:grid-cols-3">
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Total Events
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {events.length}
            </p>
          </div>
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Feed Events
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {recentFeeds.length}
            </p>
          </div>
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Portions (Recent)
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {totalPortions}
            </p>
          </div>
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Latest Distance
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {latestTelemetry?.distance_cm ?? "--"} cm
            </p>
          </div>
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Latest Food Level
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {latestTelemetry?.level ?? "Unknown"}
            </p>
          </div>
          <div className="rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
            <p className="text-xs uppercase tracking-[0.16em] text-slate-400">
              Sensor Samples
            </p>
            <p className="mt-2 text-3xl font-bold text-slate-100">
              {telemetryEvents.length}
            </p>
          </div>
        </section>
      ) : null}

      {activeTab === "settings" ? (
        <section className="mt-5 rounded-2xl border border-slate-700 bg-slate-900/60 p-4">
          <h2 className="text-lg font-semibold text-slate-100">Cloud Settings</h2>
          <p className="mt-2 text-sm text-slate-300">
            Environment variables are read from <code>.env.local</code>.
          </p>
          <ul className="mt-3 space-y-2 text-sm text-slate-300">
            <li>
              <strong className="text-slate-100">URL:</strong>{" "}
              {process.env.NEXT_PUBLIC_SUPABASE_URL ? "Configured" : "Missing"}
            </li>
            <li>
              <strong className="text-slate-100">Anon Key:</strong>{" "}
              {process.env.NEXT_PUBLIC_SUPABASE_ANON_KEY ? "Configured" : "Missing"}
            </li>
            <li>
              <strong className="text-slate-100">Active Device:</strong> {deviceId}
            </li>
          </ul>
        </section>
      ) : null}

      <nav className="fixed bottom-4 left-1/2 z-50 flex w-[min(96vw,560px)] -translate-x-1/2 gap-2 rounded-2xl border border-slate-700 bg-slate-900/90 p-2 shadow-2xl shadow-black/40 backdrop-blur">
        <button
          className={`tab-btn ${activeTab === "home" ? "tab-active" : ""}`}
          onClick={() => setActiveTab("home")}
        >
          Home
        </button>
        <button
          className={`tab-btn ${activeTab === "stats" ? "tab-active" : ""}`}
          onClick={() => setActiveTab("stats")}
        >
          Stats
        </button>
        <button
          className={`tab-btn ${activeTab === "settings" ? "tab-active" : ""}`}
          onClick={() => setActiveTab("settings")}
        >
          Settings
        </button>
      </nav>
    </main>
  );
}
