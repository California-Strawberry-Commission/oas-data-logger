import { parseArgs } from "node:util";
import {
  enumName,
  EXC_CAUSES,
  FILE_WRITE_ISSUE_TYPES,
  LOG_LEVELS,
  STREAM_TYPES,
  WIFI_REASONS,
} from "./lib/device-health";
import {
  createPrismaClient,
  EnvName,
  isEnvName,
  loadEnvFile,
  requireEnv,
} from "./lib/firmware";

//#region CLI Args

const DEFAULT_SINCE = "24h";
const DEFAULT_LIMIT = 50;

function printUsageAndExit(code = 0) {
  console.log(`
Given a Device ID, shows a summary of its DeviceFileWriteIssues, DeviceLogLines,
DeviceWifiDisconnectEvents, and DeviceCrashes received within a time range.

Usage:
  show-device-issues
    --env local|preview|prod
    --device <id>               Device ID
    [--since <time>]            start of the range (default: ${DEFAULT_SINCE})
    [--until <time>]            end of the range (default: now)
    [--limit <int>]             max detail rows per section (default: ${DEFAULT_LIMIT})

  <time> is either a duration before now (e.g. 90m, 24h, 7d, 2w) or a date/time
  parseable by Date (e.g. 2026-12-01, 2026-12-01T08:00:00Z).
`);
  process.exit(code);
}

const {
  values: {
    env: envRaw,
    device: deviceIdRaw,
    since: sinceRaw,
    until: untilRaw,
    limit: limitRaw,
    help,
  },
} = parseArgs({
  options: {
    env: { type: "string" },
    device: { type: "string" },
    since: { type: "string" },
    until: { type: "string" },
    limit: { type: "string" },
    help: { type: "boolean" },
  },
  strict: true,
});

if (help) {
  printUsageAndExit(0);
}

if (!envRaw || !deviceIdRaw) {
  printUsageAndExit(2);
}

if (!isEnvName(envRaw!)) {
  throw new Error(`env must be local, preview, or prod`);
}
const env: EnvName = envRaw!;
const deviceId = deviceIdRaw!;

const DURATION_UNITS_MS: Record<string, number> = {
  m: 60_000,
  h: 3_600_000,
  d: 86_400_000,
  w: 604_800_000,
};

// Parses a duration before `now` (e.g. "24h") or an absolute date/time
function parseTime(name: string, raw: string, now: Date): Date {
  const duration = /^(\d+(?:\.\d+)?)([mhdw])$/.exec(raw);
  if (duration) {
    const ms = Number(duration[1]) * DURATION_UNITS_MS[duration[2]];
    return new Date(now.getTime() - ms);
  }
  const date = new Date(raw);
  if (Number.isNaN(date.getTime())) {
    throw new Error(
      `${name} must be a duration (e.g. 24h, 7d) or a date/time, got "${raw}"`,
    );
  }
  return date;
}

const now = new Date();
const since = parseTime("since", sinceRaw ?? DEFAULT_SINCE, now);
const until = untilRaw ? parseTime("until", untilRaw, now) : now;
if (since >= until) {
  throw new Error(`since must be before until`);
}

const limit = limitRaw === undefined ? DEFAULT_LIMIT : Number(limitRaw);
if (!Number.isInteger(limit) || limit <= 0) {
  throw new Error(`limit must be a positive integer`);
}

//#endregion

function formatUptime(ms: bigint): string {
  const totalSec = Number(ms / 1000n);
  const h = Math.floor(totalSec / 3600);
  const m = Math.floor((totalSec % 3600) / 60);
  const s = totalSec % 60;
  return `${h}h${String(m).padStart(2, "0")}m${String(s).padStart(2, "0")}s`;
}

function hex(n: bigint | number): string {
  return `0x${n.toString(16).padStart(8, "0")}`;
}

function truncate(s: string, max: number): string {
  return s.length > max ? `${s.slice(0, max - 1)}…` : s;
}

function printHeader(title: string, rows: number) {
  console.log(
    `\n${"=".repeat(80)}\n${title}: ${rows} row(s)\n${"=".repeat(80)}`,
  );
}

function printLimitNote(shown: number, total: number) {
  if (shown < total) {
    console.log(
      `Showing the newest ${shown} of ${total} rows. Pass --limit to show more.`,
    );
  }
}

/**
 * Groups rows by `key`, summing each row's coalesced `count` into occurrences.
 * `init` builds the group's identifying columns and `merge` folds in any extra
 * per-row stats. Groups are sorted by occurrences with the highest first.
 */
function groupRows<
  T extends { count: number; bootCount: number },
  G extends object,
>(
  rows: T[],
  key: (row: T) => string,
  init: (row: T) => G,
  merge?: (group: G, row: T) => void,
) {
  const groups = new Map<
    string,
    { group: G; rows: number; occurrences: number; boots: Set<number> }
  >();
  for (const row of rows) {
    const k = key(row);
    let entry = groups.get(k);
    if (!entry) {
      entry = { group: init(row), rows: 0, occurrences: 0, boots: new Set() };
      groups.set(k, entry);
    }
    entry.rows++;
    entry.occurrences += row.count;
    entry.boots.add(row.bootCount);
    merge?.(entry.group, row);
  }
  return [...groups.values()]
    .sort((a, b) => b.occurrences - a.occurrences)
    .map(({ group, rows, occurrences, boots }) => ({
      ...group,
      rows,
      occurrences,
      boots: boots.size,
    }));
}

async function main() {
  loadEnvFile(env);

  const prisma = createPrismaClient(requireEnv("DATABASE_URL"));

  try {
    const device = await prisma.device.findUnique({
      where: { id: deviceId },
      select: { id: true },
    });
    if (!device) {
      throw new Error(`No Device found with id ${deviceId}`);
    }

    const inHeartbeatRange = {
      deviceId,
      heartbeat: { receivedAt: { gte: since, lt: until } },
    };
    const heartbeatSelect = {
      select: { receivedAt: true, firmwareBuild: true, deviceType: true },
    };

    function heartbeatColumns(hb: {
      receivedAt: Date;
      firmwareBuild: number;
      deviceType: string;
    }) {
      return {
        receivedAt: hb.receivedAt.toISOString(),
        build: `${hb.deviceType}#${hb.firmwareBuild}`,
      };
    }

    // Newest first. Heartbeat events are created as heartbeats arrive, so the
    // id orders them by when the server received them.
    const [
      fileWriteIssues,
      logLines,
      wifiDisconnectEvents,
      crashes,
      heartbeatCount,
    ] = await Promise.all([
      prisma.deviceFileWriteIssue.findMany({
        where: inHeartbeatRange,
        orderBy: { id: "desc" },
        include: { heartbeat: heartbeatSelect },
      }),
      prisma.deviceLogLine.findMany({
        where: inHeartbeatRange,
        orderBy: { id: "desc" },
        include: { heartbeat: heartbeatSelect },
      }),
      prisma.deviceWifiDisconnectEvent.findMany({
        where: inHeartbeatRange,
        orderBy: { id: "desc" },
        include: { heartbeat: heartbeatSelect },
      }),
      prisma.deviceCrash.findMany({
        where: { deviceId, receivedAt: { gte: since, lt: until } },
        orderBy: { receivedAt: "desc" },
      }),
      prisma.deviceHeartbeat.count({
        where: { deviceId, receivedAt: { gte: since, lt: until } },
      }),
    ]);

    // Print summary
    console.log(`Device:     ${deviceId}`);
    console.log(`Range:      ${since.toISOString()} to ${until.toISOString()}`);
    console.table({
      fileWriteIssues: fileWriteIssues.length,
      logLines: logLines.length,
      wifiDisconnectEvents: wifiDisconnectEvents.length,
      crashes: crashes.length,
    });
    if (heartbeatCount === 0) {
      console.warn(
        `WARNING: No heartbeats in range, so no heartbeat-reported events can be shown.`,
      );
    }

    // Print crashes
    printHeader("DeviceCrashes", crashes.length);
    if (crashes.length > 0) {
      const shown = crashes.slice(0, limit);
      console.table(
        shown.map((crash) => ({
          id: crash.id,
          receivedAt: crash.receivedAt.toISOString(),
          boot: crash.bootCount,
          task: crash.task,
          cause: enumName(EXC_CAUSES, crash.cause),
          backtraceCorrupted: crash.backtraceCorrupted,
        })),
      );
      printLimitNote(shown.length, crashes.length);
      console.log(
        `For a symbolized stack trace: npm run show-device-crash -- --env ${env} --id <id>`,
      );
    }

    // Print file write issues summary and rows
    printHeader("DeviceFileWriteIssues", fileWriteIssues.length);
    if (fileWriteIssues.length > 0) {
      console.log("Summary by type:");
      console.table(
        groupRows(
          fileWriteIssues,
          (i) => `${i.type}:${i.streamType}`,
          (i) => ({
            type: enumName(FILE_WRITE_ISSUE_TYPES, i.type),
            streamType: enumName(STREAM_TYPES, i.streamType),
            maxAttempts: 0,
            maxDurationMs: 0,
          }),
          (g, i) => {
            g.maxAttempts = Math.max(g.maxAttempts, i.maxAttempts);
            g.maxDurationMs = Math.max(g.maxDurationMs, i.maxDurationMs);
          },
        ),
      );
      const shown = fileWriteIssues.slice(0, limit);
      console.log("Details:");
      console.table(
        shown.map((i) => ({
          id: i.id,
          ...heartbeatColumns(i.heartbeat),
          boot: i.bootCount,
          type: enumName(FILE_WRITE_ISSUE_TYPES, i.type),
          streamType: enumName(STREAM_TYPES, i.streamType),
          count: i.count,
          firstUptime: formatUptime(i.uptimeMs),
          lastUptime: formatUptime(i.lastUptimeMs),
          maxAttempts: i.maxAttempts,
          maxDurationMs: i.maxDurationMs,
        })),
      );
      printLimitNote(shown.length, fileWriteIssues.length);
    }

    // Print wifi disconnect events summary and rows
    printHeader("DeviceWifiDisconnectEvents", wifiDisconnectEvents.length);
    if (wifiDisconnectEvents.length > 0) {
      console.log("Summary by reason:");
      console.table(
        groupRows(
          wifiDisconnectEvents,
          (e) => `${e.reason}:${e.wasConnected}`,
          (e) => ({
            reason: enumName(WIFI_REASONS, e.reason),
            wasConnected: e.wasConnected,
            minRssi: e.rssi,
            maxRssi: e.rssi,
          }),
          (g, e) => {
            g.minRssi = Math.min(g.minRssi, e.rssi);
            g.maxRssi = Math.max(g.maxRssi, e.rssi);
          },
        ),
      );
      const shown = wifiDisconnectEvents.slice(0, limit);
      console.log("Details:");
      console.table(
        shown.map((e) => ({
          id: e.id,
          ...heartbeatColumns(e.heartbeat),
          boot: e.bootCount,
          reason: enumName(WIFI_REASONS, e.reason),
          wasConnected: e.wasConnected,
          rssi: e.rssi,
          count: e.count,
          firstUptime: formatUptime(e.uptimeMs),
          lastUptime: formatUptime(e.lastUptimeMs),
        })),
      );
      printLimitNote(shown.length, wifiDisconnectEvents.length);
    }

    // Print error log summary and rows
    printHeader("DeviceLogLines", logLines.length);
    if (logLines.length > 0) {
      console.log("Summary by source line:");
      console.table(
        groupRows(
          logLines,
          (l) => `${l.level}:${l.file}:${l.line}`,
          // Rows are newest first, so the first row seen has the latest msg
          (l) => ({
            level: enumName(LOG_LEVELS, l.level),
            source: `${l.file}:${l.line}`,
            latestMsg: truncate(l.msg, 60),
          }),
        ),
      );
      const shown = logLines.slice(0, limit);
      console.log("Details:");
      console.table(
        shown.map((l) => ({
          id: l.id,
          ...heartbeatColumns(l.heartbeat),
          boot: l.bootCount,
          level: enumName(LOG_LEVELS, l.level),
          source: `${l.file}:${l.line}`,
          count: l.count,
          firstUptime: formatUptime(l.uptimeMs),
          lastUptime: formatUptime(l.lastUptimeMs),
          msg: truncate(l.msg, 60),
        })),
      );
      printLimitNote(shown.length, logLines.length);
    }
  } finally {
    await prisma.$disconnect();
  }
}

main().catch((err) => {
  console.error("ERROR:", err?.message ?? err);
  process.exit(1);
});
