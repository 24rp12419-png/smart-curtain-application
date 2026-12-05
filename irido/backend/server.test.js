import assert from "node:assert/strict";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { afterEach, test } from "node:test";
import { createApiServer } from "./server.js";

const DEFAULT_SETTINGS = {
  lightThresholdPercent: 78,
  group1RunSeconds: 5,
  group2RunSeconds: 5,
  groupShiftDelaySeconds: 2,
};

const temporaryDirectories = [];

async function startTestServer({
  commandAckTimeoutMs = 100,
  deviceToken,
  dashboardToken,
} = {}) {
  const directory = await mkdtemp(path.join(os.tmpdir(), "irido-api-"));
  temporaryDirectories.push(directory);
  const settingsPath = path.join(directory, "settings.json");
  await writeFile(settingsPath, JSON.stringify(DEFAULT_SETTINGS));
  const server = await createApiServer({
    settingsPath,
    onlineTimeoutMs: 100,
    commandAckTimeoutMs,
    deviceToken: deviceToken || "",
    dashboardToken: dashboardToken || "",
    production: false,
  });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const address = server.address();
  return {
    server,
    settingsPath,
    baseUrl: `http://127.0.0.1:${address.port}`,
  };
}

afterEach(async () => {
  await Promise.all(
    temporaryDirectories.splice(0).map((directory) =>
      rm(directory, { recursive: true, force: true }),
    ),
  );
});

test("health is public while dashboard and device APIs require separate tokens", async () => {
  const { server, baseUrl } = await startTestServer({
    deviceToken: "device-test-token",
    dashboardToken: "dashboard-test-token",
  });
  try {
    const healthResponse = await fetch(`${baseUrl}/api/health`);
    assert.equal(healthResponse.status, 200);

    const deniedDashboard = await fetch(`${baseUrl}/api/status`);
    assert.equal(deniedDashboard.status, 401);

    const dashboardResponse = await fetch(`${baseUrl}/api/status`, {
      headers: { Authorization: "Bearer dashboard-test-token" },
    });
    assert.equal(dashboardResponse.status, 200);

    const deniedDevice = await fetch(`${baseUrl}/api/device/settings`, {
      headers: { Authorization: "Bearer dashboard-test-token" },
    });
    assert.equal(deniedDevice.status, 401);

    const deviceResponse = await fetch(`${baseUrl}/api/device/settings`, {
      headers: { Authorization: "Bearer device-test-token" },
    });
    assert.equal(deviceResponse.status, 200);
  } finally {
    await new Promise((resolve, reject) =>
      server.close((error) => (error ? reject(error) : resolve())),
    );
  }
});

test("production server refuses to start without both API tokens", async () => {
  await assert.rejects(
    createApiServer({
      settingsPath: path.join(os.tmpdir(), `irido-${Date.now()}.json`),
      production: true,
    }),
    /DEVICE_TOKEN and DASHBOARD_TOKEN are required/,
  );
});

test("a new deployment initializes and persists default settings", async () => {
  const directory = await mkdtemp(path.join(os.tmpdir(), "irido-api-"));
  temporaryDirectories.push(directory);
  const settingsPath = path.join(directory, "settings.json");

  await createApiServer({ settingsPath, production: false });

  assert.deepEqual(JSON.parse(await readFile(settingsPath, "utf8")), {
    lightThresholdPercent: 50,
    group1RunSeconds: 10,
    group2RunSeconds: 10,
    groupShiftDelaySeconds: 4,
  });
});

test("settings load, validate, and persist", async () => {
  const { server, settingsPath, baseUrl } = await startTestServer();
  try {
    const response = await fetch(`${baseUrl}/api/settings`);
    assert.equal(response.status, 200);
    assert.deepEqual(await response.json(), DEFAULT_SETTINGS);

    const updatedSettings = {
      ...DEFAULT_SETTINGS,
      lightThresholdPercent: 60,
    };
    const updateResponse = await fetch(`${baseUrl}/api/settings`, {
      method: "PUT",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(updatedSettings),
    });
    assert.equal(updateResponse.status, 200);
    assert.deepEqual(await updateResponse.json(), updatedSettings);
    assert.deepEqual(
      JSON.parse(await readFile(settingsPath, "utf8")),
      updatedSettings,
    );

    const invalidResponse = await fetch(`${baseUrl}/api/settings`, {
      method: "PUT",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ...updatedSettings, group1RunSeconds: 0 }),
    });
    assert.equal(invalidResponse.status, 400);
  } finally {
    await new Promise((resolve, reject) =>
      server.close((error) => (error ? reject(error) : resolve())),
    );
  }
});

test("telemetry updates dashboard status and expires when stale", async () => {
  const { server, baseUrl } = await startTestServer();
  try {
    const initialResponse = await fetch(`${baseUrl}/api/status`);
    const initial = await initialResponse.json();
    assert.equal(initialResponse.status, 200);
    assert.equal(initial.online, false);
    assert.equal(initial.backendAvailable, true);

    const telemetry = {
      online: true,
      sensorOk: true,
      sensorValidated: true,
      ldrRaw: 420,
      brightnessPercent: 59,
      systemRunning: false,
      relayForward: false,
      relayReverse: false,
    };
    const postResponse = await fetch(`${baseUrl}/api/device/telemetry`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(telemetry),
    });
    assert.equal(postResponse.status, 200);

    const statusResponse = await fetch(`${baseUrl}/api/status`);
    const status = await statusResponse.json();
    assert.equal(status.online, true);
    assert.equal(status.sensorStatus, "OK");
    assert.equal(status.ldrRaw, 420);
    assert.equal(status.lightThresholdPercent, DEFAULT_SETTINGS.lightThresholdPercent);

    await new Promise((resolve) => setTimeout(resolve, 120));
    const staleResponse = await fetch(`${baseUrl}/api/status`);
    assert.equal((await staleResponse.json()).online, false);
  } finally {
    await new Promise((resolve, reject) =>
      server.close((error) => (error ? reject(error) : resolve())),
    );
  }
});

test("commands are delivered once and require a matching acknowledgement", async () => {
  const { server, baseUrl } = await startTestServer();
  try {
    const queuedResponse = await fetch(`${baseUrl}/api/command`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ command: "START" }),
    });

    assert.equal(queuedResponse.status, 202);

    const commandResponse = await fetch(
      `${baseUrl}/api/device/next-command`,
    );
    assert.equal(commandResponse.status, 200);
    const command = await commandResponse.json();
    assert.equal(command.command, "START");

    const blockedResponse = await fetch(
      `${baseUrl}/api/device/next-command`,
    );
    assert.equal(blockedResponse.status, 204);

    const acknowledgement = await fetch(`${baseUrl}/api/device/ack`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        commandId: command.id,
        success: true,
        error: "Command applied",
      }),
    });
    assert.equal(acknowledgement.status, 200);

    const emptyResponse = await fetch(
      `${baseUrl}/api/device/next-command`,
    );
    assert.equal(emptyResponse.status, 204);

    const invalidCommand = await fetch(`${baseUrl}/api/command`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ command: "REBOOT" }),
    });
    assert.equal(invalidCommand.status, 400);
  } finally {
    await new Promise((resolve, reject) =>
      server.close((error) => (error ? reject(error) : resolve())),
    );
  }
});

test("an unacknowledged command cannot block later dashboard commands", async () => {
  const { server, baseUrl } = await startTestServer({
    commandAckTimeoutMs: 25,
  });
  try {
    const firstQueued = await fetch(`${baseUrl}/api/command`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ command: "DEPEND" }),
    });
    assert.equal(firstQueued.status, 202);

    const firstDelivery = await fetch(
      `${baseUrl}/api/device/next-command`,
    );
    const firstCommand = await firstDelivery.json();
    assert.equal(firstCommand.command, "DEPEND");

    await new Promise((resolve) => setTimeout(resolve, 35));
    const secondQueued = await fetch(`${baseUrl}/api/command`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ command: "DEPEND" }),
    });
    assert.equal(secondQueued.status, 202);

    const secondDelivery = await fetch(
      `${baseUrl}/api/device/next-command`,
    );
    const secondCommand = await secondDelivery.json();
    assert.equal(secondDelivery.status, 200);
    assert.equal(secondCommand.command, "DEPEND");
    assert.notEqual(secondCommand.id, firstCommand.id);
  } finally {
    await new Promise((resolve, reject) =>
      server.close((error) => (error ? reject(error) : resolve())),
    );
  }
});
