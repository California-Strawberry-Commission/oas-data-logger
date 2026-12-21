// Names for the numeric enums the firmware reports in device health data.
// Keep in sync with the firmware headers named on each table.

// Xtensa EXCCAUSE values
export const EXC_CAUSES: Record<number, string> = {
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

// dlf::FileWriteIssue::Type (dlflib/include/dlflib/dlf_logfile.h)
export const FILE_WRITE_ISSUE_TYPES: Record<number, string> = {
  0: "RECOVERED",
  1: "ABANDONED",
  2: "SIZE_MISMATCH",
};

// dlf::dlf_stream_type_e (dlflib/include/dlflib/dlf_types.h)
export const STREAM_TYPES: Record<number, string> = {
  0: "POLLED",
  1: "EVENT",
};

// ezlog::Level (oas-logger/lib/ezlog/include/EzLog.h)
export const LOG_LEVELS: Record<number, string> = {
  0: "DEBUG",
  1: "INFO",
  2: "WARN",
  3: "ERROR",
};

// ESP-IDF wifi_err_reason_t
export const WIFI_REASONS: Record<number, string> = {
  1: "UNSPECIFIED",
  2: "AUTH_EXPIRE",
  3: "AUTH_LEAVE",
  4: "DISASSOC_DUE_TO_INACTIVITY",
  5: "ASSOC_TOOMANY",
  6: "CLASS2_FRAME_FROM_NONAUTH_STA",
  7: "CLASS3_FRAME_FROM_NONASSOC_STA",
  8: "ASSOC_LEAVE",
  9: "ASSOC_NOT_AUTHED",
  10: "DISASSOC_PWRCAP_BAD",
  11: "DISASSOC_SUPCHAN_BAD",
  12: "BSS_TRANSITION_DISASSOC",
  13: "IE_INVALID",
  14: "MIC_FAILURE",
  15: "4WAY_HANDSHAKE_TIMEOUT",
  16: "GROUP_KEY_UPDATE_TIMEOUT",
  17: "IE_IN_4WAY_DIFFERS",
  18: "GROUP_CIPHER_INVALID",
  19: "PAIRWISE_CIPHER_INVALID",
  20: "AKMP_INVALID",
  21: "UNSUPP_RSN_IE_VERSION",
  22: "INVALID_RSN_IE_CAP",
  23: "802_1X_AUTH_FAILED",
  24: "CIPHER_SUITE_REJECTED",
  200: "BEACON_TIMEOUT",
  201: "NO_AP_FOUND",
  202: "AUTH_FAIL",
  203: "ASSOC_FAIL",
  204: "HANDSHAKE_TIMEOUT",
  205: "CONNECTION_FAIL",
  206: "AP_TSF_RESET",
  207: "ROAMING",
  208: "ASSOC_COMEBACK_TIME_TOO_LONG",
  209: "SA_QUERY_TIMEOUT",
  210: "NO_AP_FOUND_W_COMPATIBLE_SECURITY",
  211: "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD",
  212: "NO_AP_FOUND_IN_RSSI_THRESHOLD",
};

// Returns "NAME (n)", or "unknown (n)" if n isn't in the table
export function enumName(table: Record<number, string>, n: number): string {
  return `${table[n] ?? "unknown"} (${n})`;
}
