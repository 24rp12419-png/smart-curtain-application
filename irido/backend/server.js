import { createServer } from "node:http";
import { randomUUID, timingSafeEqual } from "node:crypto";
import { readFile, rename, writeFile } from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";

const directory = path.dirname(fileURLToPath(import.meta.url));
const DEFAULT_SETTINGS = {
  lightThresholdPercent: 50,
  group1RunSeconds: 10,
  group2RunSeconds: 10,
  groupShiftDelaySeconds: 4,
};
const SETTINGS_RULES = {
  lightThresholdPercent: [0, 100],
  group1RunSeconds: [1, 300],
  group2RunSeconds: [1, 300],
  groupShiftDelaySeconds: [1, 60],
};
const MAX_BODY_BYTES = 16 * 1024;
const ONLINE_TIMEOUT_MS = 10_000;
const COMMAND_ACK_TIMEOUT_MS = 5_000;
const FRONTEND_DIRECTORY = path.resolve(directory, "../frontend/dist");
const CONTENT_TYPES = {
  ".css": "text/css; charset=utf-8",
  ".html": "text/html; charset=utf-8",
  ".ico": "image/x-icon",
  ".js": "text/javascript; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".svg": "image/svg+xml",
};

class HttpError extends Error {
  constructor(status, message) {
    super(message);
    this.status = status;
  }
}

function isObject(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function validateSettings(value) {
  if (!isObject(value)) {
    throw new HttpError(400, "Settings must be a JSON object");
  }

  const keys = Object.keys(SETTINGS_RULES);
  const unknownKeys = Object.keys(value).filter((key) => !keys.includes(key));
  if (unknownKeys.length > 0) {
    throw new HttpError(400, `Unknown setting: ${unknownKeys[0]}`);
  }

  const settings = {};
  for (const [key, [minimum, maximum]] of Object.entries(SETTINGS_RULES)) {
    const setting = value[key];
    if (
      !Number.isInteger(setting) ||
      setting < minimum ||
      setting > maximum
    ) {
      throw new HttpError(
        400,
        `${key} must be an integer from ${minimum} to ${maximum}`,
      );
    }
    settings[key] = setting;
  }
  return settings;
}

async function readJsonBody(request) {
  const chunks = [];
  let bytes = 0;
  let tooLarge = false;
  for await (const chunk of request) {
    bytes += chunk.length;
    if (bytes > MAX_BODY_BYTES) {
      tooLarge = true;
    } else {
      chunks.push(chunk);
    }
  }
  if (tooLarge) {
    throw new HttpError(413, "Request body is too large");
  }

  let body;
  try {
    body = JSON.parse(Buffer.concat(chunks).toString("utf8"));
  } catch {
    throw new HttpError(400, "Request body must be valid JSON");
  }
  if (!isObject(body)) {
    throw new HttpError(400, "Request body must be a JSON object");
  }
  return body;
}

function sendJson(response, status, value) {
  response.writeHead(status, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store",
    "X-Content-Type-Options": "nosniff",
  });
  response.end(JSON.stringify(value));
}

function hasBearerToken(request, expectedToken) {
  const authorization = request.headers.authorization;
  if (!expectedToken || typeof authorization !== "string") {
    return false;
  }

  const prefix = "Bearer ";
  if (!authorization.startsWith(prefix)) {
    return false;
  }

  const supplied = Buffer.from(authorization.slice(prefix.length));
  const expected = Buffer.from(expectedToken);
  return (
    supplied.length === expected.length &&
    timingSafeEqual(supplied, expected)
  );
}

async function serveFrontend(request, response, pathname) {
  if (request.method !== "GET" && request.method !== "HEAD") {
    return false;
  }

  let decodedPath;
  try {
    decodedPath = decodeURIComponent(pathname);
  } catch {
    sendJson(response, 400, { error: "Invalid URL path" });
    return true;
  }

  const relativePath =
    decodedPath === "/" ? "index.html" : decodedPath.replace(/^\/+/, "");
  let filePath = path.resolve(FRONTEND_DIRECTORY, relativePath);
  if (
    filePath !== FRONTEND_DIRECTORY &&
    !filePath.startsWith(`${FRONTEND_DIRECTORY}${path.sep}`)
  ) {
    sendJson(response, 400, { error: "Invalid URL path" });
    return true;
  }

  let contents;
  try {
    contents = await readFile(filePath);
  } catch (error) {
    if (error.code !== "ENOENT" && error.code !== "EISDIR") {
      throw error;
    }
    if (path.extname(decodedPath) || decodedPath.startsWith("/assets/")) {
      sendJson(response, 404, { error: "Not found" });
      return true;
    }
    filePath = path.join(FRONTEND_DIRECTORY, "index.html");
    contents = await readFile(filePath);
  }

  response.writeHead(200, {
    "Content-Type":
      CONTENT_TYPES[path.extname(filePath)] || "application/octet-stream",
    "Cache-Control": "no-store",
    "X-Content-Type-Options": "nosniff",
  });
  response.end(request.method === "HEAD" ? undefined : contents);
  return true;
}

function offlineStatus(settings) {
  return {
    online: false,
    brightness: null,
    brightnessPercent: null,
    ldrRaw: null,
    sensorStatus: "OFFLINE",
    sensorMessage: "Waiting for ESP8266 telemetry",
    sensorFault: false,
    sensorValidated: false,
    curtainPositionPercent: null,
    curtainPositionPermille: null,
    relayState: false,
    relayForward: false,
    relayReverse: false,
    relayCountdownSeconds: null,
    relayCountdownGroup: "NONE",
    manualStep: 0,
    motorState: "STOPPED",
    systemRunning: false,
    openLimit: null,
    closeLimit: null,
    backendAvailable: true,
    mode: "STOPPED",
    lastCommand: "None",
    ...settings,
  };
}

function buildStatus(telemetry, receivedAt, settings, lastAcknowledgement) {
  if (!telemetry) {
    return offlineStatus(settings);
  }

  const online = Date.now() - receivedAt <= ONLINE_TIMEOUT_MS;
  const sensorFault = telemetry.sensorFault === true;
  const sensorValidated = telemetry.sensorValidated === true;
  const sensorStatus = !online
    ? "OFFLINE"
    : sensorFault
      ? "FAULT"
      : sensorValidated
        ? "OK"
        : telemetry.sensorOk === true
          ? "VALIDATING"
          : "OFFLINE";
  return {
    ...telemetry,
    online,
    sensorStatus,
    sensorMessage:
      online
        ? telemetry.sensorMessage || "Waiting for sensor status"
        : "ESP8266 telemetry timed out",
    motorState: telemetry.motorState || telemetry.relayAction || "STOPPED",
    backendAvailable: true,
    lastCommand:
      telemetry.lastCommand ||
      lastAcknowledgement?.command ||
      "None",
    ...settings,
  };
}

export async function createApiServer({
  settingsPath =
    process.env.SETTINGS_PATH || path.join(directory, "settings.json"),
  onlineTimeoutMs = ONLINE_TIMEOUT_MS,
  commandAckTimeoutMs = COMMAND_ACK_TIMEOUT_MS,
  deviceToken = process.env.DEVICE_TOKEN || "",
  dashboardToken = process.env.DASHBOARD_TOKEN || "",
  production = process.env.NODE_ENV === "production",
} = {}) {
  if (Boolean(deviceToken) !== Boolean(dashboardToken)) {
    throw new Error("DEVICE_TOKEN and DASHBOARD_TOKEN must both be configured");
  }
  if (production && (!deviceToken || !dashboardToken)) {
    throw new Error(
      "DEVICE_TOKEN and DASHBOARD_TOKEN are required in production",
    );
  }
  if (deviceToken && deviceToken === dashboardToken) {
    throw new Error("DEVICE_TOKEN and DASHBOARD_TOKEN must be different");
  }

  let settings;
  try {
    settings = validateSettings(
      JSON.parse(await readFile(settingsPath, "utf8")),
    );
  } catch (error) {
    if (error.code === "ENOENT") {
      settings = { ...DEFAULT_SETTINGS };
      try {
        await writeFile(
          settingsPath,
          `${JSON.stringify(settings, null, 2)}\n`,
          "utf8",
        );
      } catch (writeError) {
        throw new Error(`Unable to initialize settings at ${settingsPath}`, {
          cause: writeError,
        });
      }
    } else if (error instanceof HttpError) {
      throw new Error(`Invalid settings in ${settingsPath}: ${error.message}`);
    } else {
      throw new Error(`Unable to load settings from ${settingsPath}`, {
        cause: error,
      });
    }
  }

  const state = {
    telemetry: null,
    telemetryAt: 0,
    queuedCommands: [],
    inFlightCommand: null,
    inFlightCommandAt: 0,
    lastAcknowledgement: null,
  };

  function expireInFlightCommand() {
    if (
      state.inFlightCommand &&
      Date.now() - state.inFlightCommandAt >= commandAckTimeoutMs
    ) {
      state.lastAcknowledgement = {
        command: state.inFlightCommand.command,
        success: false,
        message: "ESP8266 did not acknowledge the command before timeout",
        receivedAt: Date.now(),
      };
      console.warn(
        `Discarding unacknowledged ${state.inFlightCommand.command} command`,
      );
      state.inFlightCommand = null;
      state.inFlightCommandAt = 0;
    }
  }

  function getStatus() {
    expireInFlightCommand();
    const result = buildStatus(
      state.telemetry,
      state.telemetryAt,
      settings,
      state.lastAcknowledgement,
    );
    if (
      state.telemetry &&
      Date.now() - state.telemetryAt > onlineTimeoutMs
    ) {
      result.online = false;
      result.sensorStatus = "OFFLINE";
      result.sensorMessage = "ESP8266 telemetry timed out";
    }
    return result;
  }

  return createServer(async (request, response) => {
    const pathname = new URL(request.url, "http://localhost").pathname;
    try {
      if (request.method === "GET" && pathname === "/api/health") {
        return sendJson(response, 200, { ok: true });
      }

      if (pathname.startsWith("/api/device/")) {
        if (deviceToken && !hasBearerToken(request, deviceToken)) {
          return sendJson(response, 401, { error: "Unauthorized" });
        }
      } else if (pathname.startsWith("/api/")) {
        if (dashboardToken && !hasBearerToken(request, dashboardToken)) {
          return sendJson(response, 401, { error: "Unauthorized" });
        }
      } else if (await serveFrontend(request, response, pathname)) {
        return;
      }

      if (request.method === "GET" && pathname === "/api/status") {
        return sendJson(response, 200, getStatus());
      }

      if (request.method === "GET" && pathname === "/api/settings") {
        return sendJson(response, 200, settings);
      }

      if (request.method === "PUT" && pathname === "/api/settings") {
        const updatedSettings = validateSettings(await readJsonBody(request));
        const temporaryPath = `${settingsPath}.${process.pid}.tmp`;
        await writeFile(
          temporaryPath,
          `${JSON.stringify(updatedSettings, null, 2)}\n`,
          "utf8",
        );
        await rename(temporaryPath, settingsPath);
        settings = updatedSettings;
        return sendJson(response, 200, settings);
      }

      if (request.method === "POST" && pathname === "/api/command") {
        expireInFlightCommand();
        const { command } = await readJsonBody(request);
        if (!["START", "STOP", "DEPEND"].includes(command)) {
          throw new HttpError(400, "Command must be START, STOP, or DEPEND");
        }
        if (state.queuedCommands.length >= 20) {
          throw new HttpError(503, "Command queue is full");
        }
        const queuedCommand = { id: randomUUID(), command };
        state.queuedCommands.push(queuedCommand);
        return sendJson(response, 202, {
          message: `${command} command queued for ESP8266`,
          state: getStatus(),
        });
      }

      if (request.method === "GET" && pathname === "/api/device/settings") {
        return sendJson(response, 200, settings);
      }

      if (
        request.method === "POST" &&
        pathname === "/api/device/telemetry"
      ) {
        const telemetry = await readJsonBody(request);
        if (telemetry.online !== true) {
          throw new HttpError(400, "Telemetry must include online: true");
        }
        state.telemetry = telemetry;
        state.telemetryAt = Date.now();
        return sendJson(response, 200, { received: true });
      }

      if (
        request.method === "GET" &&
        pathname === "/api/device/next-command"
      ) {
        expireInFlightCommand();
        if (state.inFlightCommand || state.queuedCommands.length === 0) {
          response.writeHead(204, { "Cache-Control": "no-store" });
          return response.end();
        }
        state.inFlightCommand = state.queuedCommands.shift();
        state.inFlightCommandAt = Date.now();
        return sendJson(response, 200, state.inFlightCommand);
      }

      if (request.method === "POST" && pathname === "/api/device/ack") {
        const { commandId, success, error } = await readJsonBody(request);
        if (
          typeof commandId !== "string" ||
          typeof success !== "boolean" ||
          (error !== undefined && typeof error !== "string")
        ) {
          throw new HttpError(
            400,
            "Acknowledgement must include commandId, success, and optional error",
          );
        }
        if (!state.inFlightCommand || state.inFlightCommand.id !== commandId) {
          throw new HttpError(404, "Command acknowledgement was not found");
        }
        state.lastAcknowledgement = {
          command: state.inFlightCommand.command,
          success,
          message: error || (success ? "Command applied" : "Command failed"),
          receivedAt: Date.now(),
        };
        state.inFlightCommand = null;
        state.inFlightCommandAt = 0;
        return sendJson(response, 200, { acknowledged: true });
      }

      return sendJson(response, 404, { error: "Not found" });
    } catch (error) {
      const status = error instanceof HttpError ? error.status : 500;
      if (status === 500) {
        console.error("API request failed:", error);
      }
      if (!response.headersSent) {
        return sendJson(response, status, {
          error: status === 500 ? "Internal server error" : error.message,
        });
      }
      response.destroy();
    }
  });
}

const isDirectRun =
  process.argv[1] &&
  path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);

if (isDirectRun) {
  const host = process.env.HOST || "0.0.0.0";
  const port = Number(process.env.PORT || 3001);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error("PORT must be an integer from 1 to 65535");
  }
  const server = await createApiServer();
  server.listen(port, host, () => {
    console.log(`Irido server listening on port ${port}`);
  });
  server.on("error", (error) => {
    console.error("Irido API server error:", error);
    process.exitCode = 1;
  });
}
