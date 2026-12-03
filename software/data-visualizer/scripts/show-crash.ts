import { GetObjectCommand, S3Client } from "@aws-sdk/client-s3";
import { execFileSync } from "node:child_process";
import crypto from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { parseArgs } from "node:util";
import {
  createPrismaClient,
  EnvName,
  isDeviceType,
  isEnvName,
  loadEnvFile,
  requireEnv,
} from "./lib/firmware";

//#region CLI Args

function printUsageAndExit(code = 0) {
  console.log(`
Given a DeviceCrash ID, shows its firmware build and the symbolized stack trace.
The .elf is downloaded from the env's S3 bucket and verified against the crash's
ELF SHA256 prefix.

Usage:
  show-crash
    --env local|preview|prod
    --id <int>                  DeviceCrash ID
    [--elf <path>]              use a local .elf instead of the release's
    [--addr2line <path>]        default: PlatformIO's xtensa toolchain for the
                                device type
`);
  process.exit(code);
}

const ELF_CACHE_DIR = path.join(os.tmpdir(), "oas-crash-elf");

const {
  values: {
    env: envRaw,
    id: idRaw,
    elf: elfArg,
    addr2line: addr2lineArg,
    help,
  },
} = parseArgs({
  options: {
    env: { type: "string" },
    id: { type: "string" },
    elf: { type: "string" },
    addr2line: { type: "string" },
    help: { type: "boolean" },
  },
  strict: true,
});

if (help) {
  printUsageAndExit(0);
}

if (!envRaw || !idRaw) {
  printUsageAndExit(2);
}

if (!isEnvName(envRaw!)) {
  throw new Error(`env must be local, preview, or prod`);
}
const env: EnvName = envRaw!;

const crashId = Number(idRaw);
if (!Number.isInteger(crashId) || crashId <= 0) {
  throw new Error(`id must be a positive integer`);
}

//#endregion

// Xtensa EXCCAUSE values
const EXC_CAUSES: Record<number, string> = {
  0: "IllegalInstruction",
  1: "Syscall",
  2: "InstructionFetchError",
  3: "LoadStoreError",
  4: "Level1Interrupt",
  5: "Alloca",
  6: "IntegerDivideByZero",
  8: "Privileged",
  9: "LoadStoreAlignment",
  12: "InstrPIFDataError",
  13: "LoadStorePIFDataError",
  14: "InstrPIFAddrError",
  15: "LoadStorePIFAddrError",
  16: "InstTLBMiss",
  17: "InstTLBMultiHit",
  18: "InstFetchPrivilege",
  20: "InstFetchProhibited",
  24: "LoadStoreTLBMiss",
  25: "LoadStoreTLBMultiHit",
  26: "LoadStorePrivilege",
  28: "LoadProhibited",
  29: "StoreProhibited",
  32: "Coprocessor0Disabled",
  33: "Coprocessor1Disabled",
  34: "Coprocessor2Disabled",
  35: "Coprocessor3Disabled",
  36: "Coprocessor4Disabled",
  37: "Coprocessor5Disabled",
  38: "Coprocessor6Disabled",
  39: "Coprocessor7Disabled",
};

// PlatformIO toolchain per device type
const TOOLCHAIN: Record<string, string> = {
  V0: "xtensa-esp32",
  V1: "xtensa-esp32s3",
};

function hex(n: bigint | number): string {
  return `0x${n.toString(16).padStart(8, "0")}`;
}

function sha256File(filePath: string): string {
  return crypto
    .createHash("sha256")
    .update(fs.readFileSync(filePath))
    .digest("hex");
}

function defaultAddr2line(deviceType: string): string | null {
  const toolchain = TOOLCHAIN[deviceType];
  if (!toolchain) {
    return null;
  }
  const bin = path.join(
    os.homedir(),
    ".platformio",
    "packages",
    `toolchain-${toolchain}`,
    "bin",
    `${toolchain}-elf-addr2line`,
  );
  return fs.existsSync(bin) ? bin : null;
}

/**
 * Downloads the .elf from the env's S3 bucket into ELF_CACHE_DIR, unless it is
 * already cached.
 */
async function fetchElf(elfS3Key: string): Promise<string> {
  const elfPath = path.join(ELF_CACHE_DIR, env, elfS3Key);
  if (fs.existsSync(elfPath)) {
    return elfPath;
  }

  const s3 = new S3Client({
    region: requireEnv("AWS_REGION"),
    credentials: {
      accessKeyId: requireEnv("AWS_ACCESS_KEY_ID"),
      secretAccessKey: requireEnv("AWS_SECRET_ACCESS_KEY"),
    },
  });
  const bucket = requireEnv("S3_BUCKET_NAME");
  console.log(`Downloading s3://${bucket}/${elfS3Key}`);
  const obj = await s3.send(
    new GetObjectCommand({ Bucket: bucket, Key: elfS3Key }),
  );
  const bytes = await obj.Body!.transformToByteArray();
  fs.mkdirSync(path.dirname(elfPath), { recursive: true });
  // Write then rename so an interrupted download isn't cached
  fs.writeFileSync(`${elfPath}.tmp`, bytes);
  fs.renameSync(`${elfPath}.tmp`, elfPath);
  return elfPath;
}

/**
 * Returns one "func at file:line" description per address, or null if the
 * addresses can't be symbolized.
 */
function symbolize(
  addr2line: string,
  elfPath: string,
  addrs: bigint[],
): string[] | null {
  try {
    // Without -i, addr2line prints exactly one line per address
    const out = execFileSync(
      addr2line,
      ["-pfC", "-e", elfPath, ...addrs.map((a) => hex(a))],
      { encoding: "utf8" },
    );
    const lines = out.trimEnd().split("\n");
    return lines.length === addrs.length ? lines : null;
  } catch (err) {
    console.warn(
      `WARNING: addr2line failed: ${(err as Error)?.message ?? err}`,
    );
    return null;
  }
}

async function main() {
  loadEnvFile(env);

  const prisma = createPrismaClient(requireEnv("DATABASE_URL"));

  try {
    const crash = await prisma.deviceCrash.findUnique({
      where: { id: crashId },
    });
    if (!crash) {
      throw new Error(`No DeviceCrash found with id ${crashId}`);
    }

    console.log("Crash:");
    console.table({
      id: crash.id,
      deviceId: crash.deviceId,
      receivedAt: crash.receivedAt.toISOString(),
      bootCount: crash.bootCount,
      task: crash.task,
      cause: `${crash.cause} (${EXC_CAUSES[crash.cause] ?? "unknown"})`,
      pc: hex(crash.pc),
      vaddr: hex(crash.vaddr),
      backtraceCorrupted: crash.backtraceCorrupted,
      elfSha256: crash.elfSha256,
    });

    // crash.bootCount is the boot after the crash, so the crashing firmware
    // ran during the previous boot. Fall back to the post-crash boot, which
    // normally runs the same firmware, if the device crashed before sending a
    // heartbeat.
    const heartbeats = await prisma.deviceHeartbeat.findMany({
      where: {
        deviceId: crash.deviceId,
        bootCount: { in: [crash.bootCount - 1, crash.bootCount] },
      },
      orderBy: { receivedAt: "desc" },
      select: {
        bootCount: true,
        firmwareBuild: true,
        deviceType: true,
        otaChannel: true,
      },
    });
    const heartbeat =
      heartbeats.find((hb) => hb.bootCount === crash.bootCount - 1) ??
      heartbeats.find((hb) => hb.bootCount === crash.bootCount);

    const release =
      heartbeat && isDeviceType(heartbeat.deviceType)
        ? await prisma.firmwareRelease.findUnique({
            where: {
              deviceType_buildNumber: {
                deviceType: heartbeat.deviceType,
                buildNumber: heartbeat.firmwareBuild,
              },
            },
          })
        : null;

    // Resolve the .elf and verify it against the crash
    let elfPath: string | null = null;
    if (elfArg) {
      elfPath = elfArg;
    } else if (release?.elfS3Key) {
      elfPath = await fetchElf(release.elfS3Key);
    }
    let elfMatch: string;
    let elfMatches = false;
    if (!elfPath) {
      elfMatch = "no .elf";
    } else {
      const elfSha256 = sha256File(elfPath);
      elfMatches = elfSha256.startsWith(crash.elfSha256.toLowerCase());
      elfMatch = elfMatches ? "Matches crash" : `MISMATCH (${elfSha256})`;
    }

    console.log("Build:");
    console.table({
      heartbeatBootCount: heartbeat?.bootCount ?? "n/a",
      firmwareBuild: heartbeat?.firmwareBuild ?? "unknown",
      deviceType: heartbeat?.deviceType ?? "unknown",
      otaChannel: heartbeat?.otaChannel ?? "unknown",
      version: release?.version ?? "n/a",
      releaseChannel: release?.channel ?? "n/a",
      gitHash: release?.gitHash ?? "n/a",
      isPublished: release?.isPublished ?? "n/a",
      elf: elfPath ?? "n/a",
      elfSha256: elfMatch,
    });

    if (!heartbeat) {
      console.warn(
        `WARNING: No heartbeat found for boot ${crash.bootCount - 1} or ${crash.bootCount}, so the build is unknown. Pass --elf to symbolize.`,
      );
    } else if (!release) {
      console.warn(
        `WARNING: No FirmwareRelease for ${heartbeat.deviceType} build ${heartbeat.firmwareBuild}. Pass --elf to symbolize.`,
      );
    }
    if (elfPath && !elfMatches) {
      console.warn(
        `WARNING: The .elf does not match the crash's ELF SHA256 ${crash.elfSha256}. Symbols below are likely wrong.`,
      );
    }

    // Symbolize the stack trace
    const addrs = [crash.pc, ...crash.backtrace];
    const addr2line =
      addr2lineArg ??
      (heartbeat ? defaultAddr2line(heartbeat.deviceType) : null);
    let symbols: string[] | null = null;
    if (elfPath && addr2line) {
      symbols = symbolize(addr2line, elfPath, addrs);
    } else if (elfPath) {
      console.warn(
        `WARNING: addr2line not found. Install the PlatformIO toolchain or pass --addr2line.`,
      );
    }

    console.log(
      `\nStack trace${crash.backtraceCorrupted ? " (backtrace corrupted)" : ""}:`,
    );
    addrs.forEach((addr, i) => {
      const symbol = symbols ? `: ${symbols[i]}` : "";
      console.log(`  #${String(i).padEnd(2)} ${hex(addr)}${symbol}`);
    });
  } finally {
    await prisma.$disconnect();
  }
}

main().catch((err) => {
  console.error("ERROR:", err?.message ?? err);
  process.exit(1);
});
