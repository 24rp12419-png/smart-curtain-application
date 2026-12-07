import React, { useEffect, useRef, useState } from "react";
import "./App.css";

const API = import.meta.env.VITE_API_URL || "/api";
const DASHBOARD_TOKEN_STORAGE_KEY = "irido.dashboardToken";
const RWANDA_TIME_FORMATTER = new Intl.DateTimeFormat("en-GB", {
  timeZone: "Africa/Kigali",
  hour: "2-digit",
  minute: "2-digit",
  second: "2-digit",
  hourCycle: "h23",
});
const STANDARD_FIELDS = new Set([
  "online",
  "recoveryRequired",
  "previousActivity",
  "previousOperationNumber",
  "brightness",
  "brightnessPercent",
  "ldrRaw",
  "sensorStatus",
  "sensorMessage",
  "sensorFault",
  "sensorValidated",
  "curtainPositionPercent",
  "curtainPositionPermille",
  "relayState",
  "relayForward",
  "relayReverse",
  "relayCountdownSeconds",
  "relayCountdownGroup",
  "manualStep",
  "motorState",
  "systemRunning",
  "openLimit",
  "closeLimit",
  "backendAvailable",
  "mode",
  "lastCommand",
  "lightThresholdPercent",
  "group1RunSeconds",
  "group2RunSeconds",
  "groupShiftDelaySeconds",
]);
const MAX_BRIGHTNESS_HISTORY = 40;
const DEFAULT_SETTINGS = {
  lightThresholdPercent: 50,
  group1RunSeconds: 10,
  group2RunSeconds: 10,
  groupShiftDelaySeconds: 4,
};
const MANUAL_STAGES = [
  { label: "READY: GROUP 1 CLOSE", next: "Press to start" },
  {
    label: "GROUP 1 CLOSE RUNNING",
    next: "Press to stop · next: Group 2 open",
  },
  { label: "READY: GROUP 2 OPEN", next: "Press to start" },
  {
    label: "GROUP 2 OPEN RUNNING",
    next: "Press to stop · next: Group 1 close",
  },
];

function App() {
  const [status, setStatus] = useState({
    online: false,
    recoveryRequired: false,
    previousActivity: "IDLE",
    previousOperationNumber: 0,
    brightness: "--",
    brightnessPercent: null,
    ldrRaw: null,
    sensorStatus: "WAITING",
    sensorMessage: "Waiting for ESP8266 telemetry",
    sensorFault: false,
    sensorValidated: false,
    curtainPositionPercent: null,
    curtainPositionPermille: null,
    relayState: null,
    relayForward: false,
    relayReverse: false,
    relayCountdownSeconds: null,
    relayCountdownGroup: "NONE",
    manualStep: 0,
    motorState: "STOPPED",
    systemRunning: false,
    openLimit: false,
    closeLimit: false,
    backendAvailable: false,
    mode: "UNKNOWN",
    lastCommand: "None",
  });
  const commandInProgress = useRef(false);
  const dashboardToken = useRef(
    sessionStorage.getItem(DASHBOARD_TOKEN_STORAGE_KEY) || "",
  );
  const relayCountdown = useRef({
    seconds: null,
    group: "NONE",
    receivedAt: 0,
  });
  const [countdownNow, setCountdownNow] = useState(Date.now());
  const [brightnessHistory, setBrightnessHistory] = useState([]);
  const [message, setMessage] = useState("Connecting to server...");
  const [loading, setLoading] = useState(false);
  const [settings, setSettings] = useState(DEFAULT_SETTINGS);
  const [settingsLoaded, setSettingsLoaded] = useState(false);
  const [settingsSaving, setSettingsSaving] = useState(false);
  const [settingsMessage, setSettingsMessage] = useState("");
  const [isDark, setIsDark] = useState(true);
  const [referenceTab, setReferenceTab] = useState("auto");
  const [loginRequired, setLoginRequired] = useState(false);
  const [loginToken, setLoginToken] = useState("");
  const [loginError, setLoginError] = useState("");

  function dashboardFetch(url, options = {}) {
    const headers = new Headers(options.headers || {});
    if (dashboardToken.current) {
      headers.set("Authorization", `Bearer ${dashboardToken.current}`);
    }
    return fetch(url, { ...options, headers });
  }

  function requireDashboardLogin() {
    dashboardToken.current = "";
    sessionStorage.removeItem(DASHBOARD_TOKEN_STORAGE_KEY);
    setLoginRequired(true);
  }

  function addBrightnessPoint(value) {
    if (!Number.isFinite(value)) return;

    setBrightnessHistory((current) => {
      const next = [...current, { value, time: Date.now() }];
      return next.length > MAX_BRIGHTNESS_HISTORY
        ? next.slice(next.length - MAX_BRIGHTNESS_HISTORY)
        : next;
    });
  }

  async function getStatus() {
    try {
      const response = await dashboardFetch(`${API}/status`);
      if (response.status === 401) {
        requireDashboardLogin();
        return;
      }
      if (!response.ok) throw new Error("Could not get status");

      const data = await response.json();
      relayCountdown.current = {
        seconds: Number.isInteger(data.relayCountdownSeconds)
          ? data.relayCountdownSeconds
          : null,
        group: data.relayCountdownGroup || "NONE",
        receivedAt: Date.now(),
      };
      if (!commandInProgress.current) {
        setStatus(data);
      }

      const rawLdrValue = Number.isInteger(data.ldrRaw)
        ? data.ldrRaw
        : Number.isInteger(data.brightness)
          ? data.brightness
          : null;
      const brightnessPercent = Number.isInteger(data.brightnessPercent)
        ? data.brightnessPercent
        : rawLdrValue === null
          ? null
          : Math.round(((1023 - rawLdrValue) / 1023) * 100);
      const sensorIsValid =
        data.sensorOk === true ||
        data.sensorStatus === "OK" ||
        data.sensorValidated === true;
      if (
        data.online === true &&
        sensorIsValid &&
        brightnessPercent !== null &&
        brightnessPercent >= 0 &&
        brightnessPercent <= 100
      ) {
        addBrightnessPoint(brightnessPercent);
      }

      setMessage((current) => {
        if (
          current !== "Connecting to server..." &&
          current !== "Backend disconnected"
        ) {
          return current;
        }
        return data.online
          ? "ESP8266 connected; live status received"
          : "Backend connected; waiting for ESP8266 telemetry";
      });
    } catch {
      setStatus((old) => ({ ...old, online: false }));
      setMessage("Backend disconnected");
    }
  }

  async function getSettings() {
    try {
      const response = await dashboardFetch(`${API}/settings`);
      if (response.status === 401) {
        requireDashboardLogin();
        return;
      }
      const data = await response.json();
      if (!response.ok) throw new Error(data.error || "Could not load settings");

      setSettings(data);
      setSettingsLoaded(true);
    } catch (error) {
      setSettingsMessage(error.message);
    }
  }

  async function signIn(event) {
    event.preventDefault();
    setLoginError("");
    const candidate = loginToken.trim();
    if (!candidate) {
      setLoginError("Enter the dashboard token.");
      return;
    }

    try {
      const response = await fetch(`${API}/status`, {
        headers: { Authorization: `Bearer ${candidate}` },
      });
      const data = await response.json();
      if (!response.ok) {
        throw new Error(data.error || "Dashboard token was rejected.");
      }

      dashboardToken.current = candidate;
      sessionStorage.setItem(DASHBOARD_TOKEN_STORAGE_KEY, candidate);
      setLoginToken("");
      setStatus(data);
      setLoginRequired(false);
      setMessage(
        data.online
          ? "ESP8266 connected; live status received"
          : "Backend connected; waiting for ESP8266 telemetry",
      );
      await getSettings();
    } catch (error) {
      setLoginError(error.message);
    }
  }

  async function saveSettings(event) {
    event.preventDefault();
    setSettingsSaving(true);
    setSettingsMessage("");

    try {
      const values = {
        lightThresholdPercent: Number(settings.lightThresholdPercent),
        group1RunSeconds: Number(settings.group1RunSeconds),
        group2RunSeconds: Number(settings.group2RunSeconds),
        groupShiftDelaySeconds: Number(settings.groupShiftDelaySeconds),
      };
      const response = await dashboardFetch(`${API}/settings`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(values),
      });
      const result = await response.json();
      if (response.status === 401) {
        requireDashboardLogin();
      }
      if (!response.ok) throw new Error(result.error || "Could not save settings");

      setSettings(result);
      setStatus((current) => ({ ...current, ...result }));
      setSettingsMessage(
        "Settings saved and queued for ESP8266 synchronization.",
      );
    } catch (error) {
      setSettingsMessage(error.message);
    } finally {
      setSettingsSaving(false);
    }
  }

  async function sendCommand(command) {
    if (
      commandInProgress.current ||
      !status.online ||
      (status.recoveryRequired === true &&
        !["RECOVER_OPEN", "RECOVER_CLOSE", "STOP"].includes(command)) ||
      (command === "DEPEND" && status.systemRunning === true)
    ) {
      return;
    }

    const previousStatus = status;
    commandInProgress.current = true;
    setLoading(true);
    setMessage(`Sending ${command} command...`);
    setStatus((current) =>
      command === "START"
        ? { ...current, systemRunning: true, manualStep: 0, mode: "AUTO" }
        : command === "STOP"
          ? {
              ...current,
              systemRunning: false,
              relayForward: false,
              relayReverse: false,
              relayState: false,
              manualStep: 0,
              motorState: "STOPPED",
              mode: "STOPPED",
            }
          : current,
    );

    try {
      const response = await dashboardFetch(`${API}/command`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ command }),
      });

      const result = await response.json();
      if (response.status === 401) {
        requireDashboardLogin();
      }

      if (!response.ok) {
        throw new Error(result.error || "Command failed");
      }

      if (result.state) {
        setStatus((current) => ({ ...current, ...result.state }));
      }
      setMessage(result.message || `${command} command sent`);
      setTimeout(getStatus, 2000);
    } catch (error) {
      setStatus(previousStatus);
      setMessage(error.message);
    } finally {
      commandInProgress.current = false;
      setLoading(false);
    }
  }

  useEffect(() => {
    if (loginRequired) {
      return undefined;
    }

    getStatus();
    getSettings();

    const timer = setInterval(getStatus, 2000);
    const countdownTimer = setInterval(() => setCountdownNow(Date.now()), 1000);
    return () => {
      clearInterval(timer);
      clearInterval(countdownTimer);
    };
  }, [loginRequired]);

  const additionalData = Object.entries(status).filter(
    ([key]) => !STANDARD_FIELDS.has(key),
  );
  const step =
    Number.isInteger(status.manualStep) &&
    status.manualStep >= 0 &&
    status.manualStep < MANUAL_STAGES.length
      ? status.manualStep
      : 0;
  const stage = MANUAL_STAGES[step];
  const autoRunning = status.systemRunning === true;
  const countdownGroup = relayCountdown.current.group;
  const countdownSeconds =
    relayCountdown.current.seconds === null
      ? null
      : Math.max(
          0,
          relayCountdown.current.seconds -
            Math.floor(
              (countdownNow - relayCountdown.current.receivedAt) / 1000,
            ),
        );

  const chartWidth = 760;
  const chartHeight = 320;
  const chartPadding = { left: 72, right: 24, top: 20, bottom: 64 };
  const threshold = Number(
    status.lightThresholdPercent ?? settings.lightThresholdPercent,
  );
  const plotWidth = chartWidth - chartPadding.left - chartPadding.right;
  const plotHeight = chartHeight - chartPadding.top - chartPadding.bottom;
  const firstTime = brightnessHistory[0]?.time ?? 0;
  const lastTime =
    brightnessHistory[brightnessHistory.length - 1]?.time ?? firstTime;
  const timeRange = lastTime - firstTime;
  const minValue = 0;
  const maxValue = 100;
  const yTicks = [0, 25, 50, 75, 100];
  const timeTicks = [0, 0.25, 0.5, 0.75, 1];
  const latestReading =
    brightnessHistory.length > 0
      ? brightnessHistory[brightnessHistory.length - 1].value
      : Number.isInteger(status.brightnessPercent)
        ? status.brightnessPercent
        : Number.isInteger(status.ldrRaw)
          ? Math.round(((1023 - status.ldrRaw) / 1023) * 100)
          : 0;
  const hasReading = status.online && Number.isFinite(latestReading);
  const readingDisplay = hasReading ? Math.round(latestReading) : "--";
  const readingPercent = Number.isFinite(latestReading)
    ? Math.max(0, Math.min(1, latestReading / 100))
    : 0;
  const thresholdAngle = -90 + (threshold / 100) * 180;

  const chartPoints = brightnessHistory.map((point) => {
    const x =
      chartPadding.left +
      (timeRange === 0 ? 0.5 : (point.time - firstTime) / timeRange) *
        plotWidth;
    const y =
      chartPadding.top +
      (1 - (point.value - minValue) / (maxValue - minValue)) * plotHeight;
    return `${x},${y}`;
  });
  const chartAreaPoints =
    chartPoints.length > 0
      ? `${chartPoints.join(" ")} ${chartWidth - chartPadding.right},${chartHeight - chartPadding.bottom} ${chartPadding.left},${chartHeight - chartPadding.bottom}`
      : "";

  const thresholdY =
    chartPadding.top +
    (1 - (threshold - minValue) / (maxValue - minValue)) * plotHeight;
  const latestPoint = brightnessHistory[brightnessHistory.length - 1];
  const latestX =
    chartPadding.left +
    (timeRange === 0
      ? 0.5
      : ((latestPoint?.time ?? firstTime) - firstTime) / timeRange) *
      plotWidth;
  const latestY =
    chartPadding.top +
    (1 - (latestReading - minValue) / (maxValue - minValue)) * plotHeight;

  if (loginRequired) {
    return (
      <div className={`app ${isDark ? "dark-theme" : "light-theme"}`}>
        <main className="container dashboard-auth-container">
          <section className="card dashboard-auth-card">
            <h1>Dashboard sign in</h1>
            <p>Enter the dashboard token configured for this service.</p>
            <form className="dashboard-auth-form" onSubmit={signIn}>
              <label className="setting-field">
                <span>Dashboard token</span>
                <input
                  type="password"
                  autoComplete="current-password"
                  value={loginToken}
                  onChange={(event) => setLoginToken(event.target.value)}
                  required
                />
              </label>
              <button className="settings-save" type="submit">
                Sign in
              </button>
              <span className="dashboard-auth-error" role="alert">
                {loginError}
              </span>
            </form>
          </section>
        </main>
      </div>
    );
  }

  return (
    <div className={`app ${isDark ? "dark-theme" : "light-theme"}`}>
      <header className="header">
        <div className="brand">
          <div className="brand-icon" aria-hidden="true">
            <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8" strokeLinecap="round" strokeLinejoin="round">
              <path d="M3 4h18M5 4v14a2 2 0 0 0 2 2h1a2 2 0 0 0 2-2V4m4 0v14a2 2 0 0 0 2 2h1a2 2 0 0 0 2-2V4" />
              <path d="M12 4v6" />
              <circle cx="12" cy="12" r="2" />
            </svg>
          </div>
          <div>
            <h2>SMART CURTAIN</h2>
            <p>Intelligent Window Control System</p>
          </div>
        </div>

        <div className="header-actions">
          <div className={`connection-pill ${status.online ? "online" : "offline"}`} role="status">
            <span className="connection-dot" />
            {status.online ? "ESP8266 Connected · Live Status" : "ESP8266 Offline"}
          </div>
          <button
            className="theme-toggle"
            type="button"
            onClick={() => setIsDark((current) => !current)}
            aria-label={`Switch to ${isDark ? "light" : "dark"} theme`}
          >
            {isDark ? "☼ Light" : "◐ Dark"}
          </button>
        </div>
      </header>

      <main className="container">
        <section className="welcome">
          <div>
            <h1>Sensor &amp; Relay Dashboard</h1>
            <p>Monitor the LDR signal and control both ESP8266 relays.</p>
          </div>
        </section>

        <section className="stats">
          <div className="card sensor-card">
            <div className="kpi-topline">
              <span>LDR INPUT · A0</span>
              <span className={`kpi-badge ${status.online && status.sensorStatus === "OK" ? "good" : status.sensorFault ? "warning" : "muted"}`}>
                {status.online ? status.sensorStatus : "OFFLINE"}
              </span>
            </div>
            <div className="kpi-value-row">
              <h2>{status.online ? status.ldrRaw ?? "--" : "OFFLINE"}</h2>
              <span className="sensor-voltage">raw / 1023</span>
            </div>
            <div className="kpi-footnote">
              <small>{status.sensorMessage}</small>
              <span>{status.sensorValidated ? "VALIDATED" : "A0"}</span>
            </div>
          </div>

          <div className="card reading-card">
            <div className="kpi-topline">
              <span>BRIGHTNESS · 0–100%</span>
              <span className={`kpi-badge ${hasReading && latestReading >= threshold ? "warning" : "good"}`}>
                {hasReading ? (latestReading >= threshold ? "BRIGHT" : "LOW LIGHT") : "NO SIGNAL"}
              </span>
            </div>
            <div className="reading-content">
              <div>
                <div className="reading-number">{readingDisplay}<span>%</span></div>
                <small>Threshold: <strong>{threshold}%</strong></small>
              </div>
              <svg className="gauge" viewBox="0 0 140 80" role="img" aria-label={`Brightness ${readingDisplay} percent`}>
                <defs>
                  <linearGradient id="gauge-gradient" x1="0%" y1="0%" x2="100%" y2="0%">
                    <stop offset="0%" stopColor="#3b82f6" />
                    <stop offset="48%" stopColor="#10b981" />
                    <stop offset="100%" stopColor="#f59e0b" />
                  </linearGradient>
                </defs>
                <path d="M 16 70 A 54 54 0 0 1 124 70" className="gauge-track" />
                <path
                  d="M 16 70 A 54 54 0 0 1 124 70"
                  className="gauge-value"
                  strokeDasharray="169.65"
                  strokeDashoffset={169.65 * (1 - readingPercent)}
                />
                <g transform={`rotate(${thresholdAngle} 70 70)`}>
                  <line x1="70" y1="8" x2="70" y2="23" className="gauge-threshold" />
                </g>
                <text x="70" y="65" textAnchor="middle" className="gauge-label">{Math.round(readingPercent * 100)}%</text>
              </svg>
            </div>
            <div className="kpi-footnote">
              <small>Inverted LDR scale · dark 0% to sunlight 100%</small>
              <span>Live sensor</span>
            </div>
          </div>

          <div className="card">
            <div className="kpi-topline">
              <span>MOTOR STATUS</span>
              <span className={`kpi-badge ${autoRunning ? "good" : "muted"}`}>
                {status.systemRunning === null ? "UNKNOWN" : `SYSTEM ${autoRunning ? "RUNNING" : "STOPPED"}`}
              </span>
            </div>
            <h2>{status.motorState || "STOPPED"}</h2>
            <small>
              {status.mode} mode · mutually interlocked relay groups
            </small>
          </div>

          <div className="card">
            <span>CURTAIN POSITION · VIRTUAL</span>
            <h2>
              {status.online && Number.isInteger(status.curtainPositionPercent)
                ? `${status.curtainPositionPercent}%`
                : "--"}
            </h2>
            <small>0% fully open · 100% fully closed</small>
          </div>

          <div className="card">
            <span>RELAY GROUP 1 · CH 1+2 · D1/GPIO 5 + D2/GPIO 4 · ACTIVE LOW</span>
            <h2>
              {status.relayForward === null
                ? "UNKNOWN"
                : status.relayForward
                  ? "ON"
                  : "OFF"}
            </h2>
            <small>Close curtain · channels 1 and 2 switch together</small>
          </div>

          <div className="card">
            <span>RELAY GROUP 2 · CH 3+4 · D0/GPIO 16 + D5/GPIO 14 · ACTIVE LOW</span>
            <h2>
              {status.relayReverse === null
                ? "UNKNOWN"
                : status.relayReverse
                  ? "ON"
                  : "OFF"}
            </h2>
            <small>Open curtain · proportional run based on position</small>
          </div>

          <div className="card">
            <span>RELAY RUN COUNTDOWN</span>
            <h2>
              {countdownGroup !== "NONE" && countdownSeconds !== null
                ? `${countdownSeconds} s`
                : "--"}
            </h2>
            <small>
              {countdownGroup === "GROUP_1"
                ? "Group 1 close remaining"
                : countdownGroup === "GROUP_2"
                  ? "Group 2 open remaining"
                  : countdownGroup === "GROUP_SHIFT"
                    ? "Group shift dead-time"
                    : "No timed relay group running"}
            </small>
          </div>

          <div className="card">
            <span>LAST COMMAND</span>
            <h2>{status.lastCommand}</h2>
          </div>
        </section>

        <section className="chart-panel">
          <div className="chart-header">
            <div>
              <div className="chart-heading">
                <h2>Brightness Trend</h2>
                <span className="threshold-chip">Threshold: {threshold}%</span>
              </div>
              <p>Live LDR signal over time · Rwanda time (CAT, UTC+2)</p>
            </div>
            <div className="chart-readout">
              <span className="connection-dot" />
              {hasReading ? `${Math.round(latestReading)}%` : "Waiting"}
            </div>
          </div>

          <div className="chart-box">
            {brightnessHistory.length > 0 ? (
              <svg
                viewBox={`0 0 ${chartWidth} ${chartHeight}`}
                className="chart-svg"
                role="img"
                aria-label="Brightness percentage over time in Rwanda"
              >
                <defs>
                  <linearGradient id="chart-area-gradient" x1="0" y1="0" x2="0" y2="1">
                    <stop offset="0%" stopColor="#10b981" stopOpacity="0.3" />
                    <stop offset="100%" stopColor="#10b981" stopOpacity="0" />
                  </linearGradient>
                </defs>
                {yTicks.map((value) => {
                  const y =
                    chartPadding.top +
                    (1 - value / maxValue) * plotHeight;
                  return (
                    <g key={value}>
                      <line
                        x1={chartPadding.left}
                        x2={chartWidth - chartPadding.right}
                        y1={y}
                        y2={y}
                        className="chart-grid-line"
                      />
                      <text
                        x={chartPadding.left - 10}
                        y={y + 4}
                        textAnchor="end"
                        className="chart-axis-tick"
                      >
                        {value}%
                      </text>
                    </g>
                  );
                })}

                {timeTicks.map((ratio) => {
                  const x = chartPadding.left + ratio * plotWidth;
                  const time = new Date(firstTime + timeRange * ratio);
                  const label = RWANDA_TIME_FORMATTER.format(time);
                  return (
                    <g key={ratio}>
                      <line
                        x1={x}
                        x2={x}
                        y1={chartHeight - chartPadding.bottom}
                        y2={chartHeight - chartPadding.bottom + 5}
                        className="chart-axis-line"
                      />
                      <text
                        x={x}
                        y={chartHeight - chartPadding.bottom + 20}
                        textAnchor={
                          ratio === 0
                            ? "start"
                            : ratio === 1
                              ? "end"
                              : "middle"
                        }
                        className="chart-axis-tick"
                      >
                        {label}
                      </text>
                    </g>
                  );
                })}

                <line
                  x1={chartPadding.left}
                  x2={chartPadding.left}
                  y1={chartPadding.top}
                  y2={chartHeight - chartPadding.bottom}
                  className="chart-axis-line"
                />
                <line
                  x1={chartPadding.left}
                  x2={chartWidth - chartPadding.right}
                  y1={chartHeight - chartPadding.bottom}
                  y2={chartHeight - chartPadding.bottom}
                  className="chart-axis-line"
                />
                <text
                  x={17}
                  y={chartHeight / 2}
                  textAnchor="middle"
                  className="chart-axis-title"
                  transform={`rotate(-90 17 ${chartHeight / 2})`}
                >
                  Brightness (%)
                </text>
                <text
                  x={chartPadding.left + plotWidth / 2}
                  y={chartHeight - 8}
                  textAnchor="middle"
                  className="chart-axis-title"
                >
                  Time (Rwanda, CAT)
                </text>

                <line
                  x1={chartPadding.left}
                  x2={chartWidth - chartPadding.right}
                  y1={thresholdY}
                  y2={thresholdY}
                  className="chart-threshold-line"
                />

                <polygon
                  points={chartAreaPoints}
                  fill="url(#chart-area-gradient)"
                />
                <polyline
                  points={chartPoints.join(" ")}
                  fill="none"
                  className="chart-signal-line"
                  strokeLinecap="round"
                  strokeLinejoin="round"
                />

                <circle
                  cx={latestX}
                  cy={latestY}
                  r="4"
                  className="chart-live-dot"
                />
              </svg>
            ) : (
              <div className="chart-empty">Waiting for LDR telemetry...</div>
            )}
          </div>
        </section>

        {additionalData.length > 0 && (
          <section className="sensor-data">
            <h2>Additional ESP8266 Data</h2>
            <div className="sensor-grid">
              {additionalData.map(([key, value]) => (
                <div className="card" key={key}>
                  <span>{key}</span>
                  <h2>
                    {value !== null && typeof value === "object"
                      ? JSON.stringify(value)
                      : String(value)}
                  </h2>
                </div>
              ))}
            </div>
          </section>
        )}

        <section className="settings-panel">
          <h2>Light &amp; Motion Settings</h2>
          <p>
            Settings persist on the server and synchronize to ESP8266 EEPROM.
            Motion starts only after the opposing relay group is off and the
            configured shift delay has elapsed.
          </p>
          <form onSubmit={saveSettings}>
            <div className="settings-grid">
              <label className="setting-field">
                <span>Light threshold (%)</span>
                <input
                  type="range"
                  min="0"
                  max="100"
                  step="1"
                  value={settings.lightThresholdPercent}
                  onChange={(event) =>
                    setSettings((current) => ({
                      ...current,
                      lightThresholdPercent: Number(event.target.value),
                    }))
                  }
                  disabled={!settingsLoaded || settingsSaving}
                />
                <small>
                  Group 1 closes at or above{" "}
                  <strong>{settings.lightThresholdPercent}%</strong>
                </small>
              </label>

              <label className="setting-field">
                <span>Group 1 close travel time (seconds)</span>
                <input
                  type="number"
                  min="1"
                  max="300"
                  step="1"
                  value={settings.group1RunSeconds}
                  onChange={(event) =>
                    setSettings((current) => ({
                      ...current,
                      group1RunSeconds: event.target.value,
                    }))
                  }
                  disabled={!settingsLoaded || settingsSaving}
                  required
                />
                <small>
                  Also sets the low-light confirmation delay in AUTO.
                </small>
              </label>

              <label className="setting-field">
                <span>Group 2 open travel time (seconds)</span>
                <input
                  type="number"
                  min="1"
                  max="300"
                  step="1"
                  value={settings.group2RunSeconds}
                  onChange={(event) =>
                    setSettings((current) => ({
                      ...current,
                      group2RunSeconds: event.target.value,
                    }))
                  }
                  disabled={!settingsLoaded || settingsSaving}
                  required
                />
                <small>
                  Full open travel; partial moves run proportionally.
                </small>
              </label>

              <label className="setting-field">
                <span>Group shift delay (seconds)</span>
                <input
                  type="number"
                  min="1"
                  max="60"
                  step="1"
                  value={settings.groupShiftDelaySeconds}
                  onChange={(event) =>
                    setSettings((current) => ({
                      ...current,
                      groupShiftDelaySeconds: event.target.value,
                    }))
                  }
                  disabled={!settingsLoaded || settingsSaving}
                  required
                />
                <small>
                  Dead-time between Group 1 and Group 2 in AUTO and DEPEND.
                </small>
              </label>
            </div>
            <div className="settings-actions">
              <button
                className="settings-save"
                type="submit"
                disabled={!settingsLoaded || settingsSaving}
              >
                {settingsSaving ? "Saving..." : "Save settings"}
              </button>
              <span role="status">{settingsMessage}</span>
            </div>
          </form>
        </section>


        {status.recoveryRequired === true && (
          <section className="control-panel" role="alert">
            <h2>Power-loss recovery required</h2>
            <p>
              The ESP8266 detected an unfinished movement after power was
              restored. The relays are OFF. The curtain position is unknown
              because this system does not use limit switches.
            </p>
            <p>
              Previous activity: <strong>{status.previousActivity}</strong>
              {" · "}Operation number: <strong>{status.previousOperationNumber}</strong>
            </p>
            <div className="buttons">
              <button className="control-btn start" disabled={loading || !status.online}
                onClick={() => sendCommand("RECOVER_OPEN")}>
                <strong>OPEN</strong>
                <small>Confirm and run the timed opening movement</small>
              </button>
              <button className="control-btn stop" disabled={loading || !status.online}
                onClick={() => sendCommand("RECOVER_CLOSE")}>
                <strong>CLOSE</strong>
                <small>Confirm and run the timed closing movement</small>
              </button>
              <button className="control-btn" disabled={loading || !status.online}
                onClick={() => sendCommand("STOP")}>
                <strong>STOP / KEEP OFF</strong>
                <small>Clear recovery and leave both relay groups OFF</small>
              </button>
            </div>
          </section>
        )}

        <section className="control-panel">
          <h2>Device Control</h2>
          <div className="buttons">
            <button
              className={`control-btn ${status.systemRunning ? "stop" : "start"}`}
              disabled={loading || !status.online || status.recoveryRequired === true}
              aria-label={
                status.systemRunning
                  ? "Stop automatic control"
                  : "Start automatic control"
              }
              onClick={() =>
                sendCommand(status.systemRunning ? "STOP" : "START")
              }
            >
              <strong>AUTOMATIC</strong>
              <small>
                {status.systemRunning
                  ? "Running — click to stop"
                  : "Stopped — click to start"}
              </small>
            </button>
            <button
              className={`control-btn manual-step-${step}`}
              disabled={loading || !status.online || autoRunning || status.recoveryRequired === true}
              aria-label={`Manual relays: ${stage.label}. ${stage.next}`}
              onClick={() => sendCommand("DEPEND")}
            >
              <strong>DEPEND</strong>
              <small>
                {!status.online
                  ? "ESP8266 offline"
                  : autoRunning
                    ? "Disabled while AUTO is running"
                    : `${stage.label} · ${stage.next} · auto-stops after its set time`}
              </small>
            </button>
          </div>

          <div className="feedback">
            <span
              className={status.online ? "status-dot green" : "status-dot red"}
            />
            {message}
          </div>
        </section>

        <section className="schedule-panel reference-panel">
          <div className="reference-heading">
            <h2>Controller Reference &amp; GPIO</h2>
            <span>ESP8266 NodeMCU</span>
          </div>
          <div className="reference-tabs" role="tablist" aria-label="Controller reference">
            <button
              type="button"
              role="tab"
              aria-selected={referenceTab === "auto"}
              className={referenceTab === "auto" ? "active" : ""}
              onClick={() => setReferenceTab("auto")}
            >
              Automatic Light Control
            </button>
            <button
              type="button"
              role="tab"
              aria-selected={referenceTab === "gpio"}
              className={referenceTab === "gpio" ? "active" : ""}
              onClick={() => setReferenceTab("gpio")}
            >
              Physical Buttons &amp; GPIO
            </button>
          </div>
          {referenceTab === "auto" ? (
            <div className="reference-content">
              <div className="reference-step">
                <span>1</span>
                <div>
                  <strong>Bright trigger (≥ {threshold}%)</strong>
                  <p>
                    Closes with Group 1 (CH 1+2), tracking proportional travel
                    toward 100% closed.
                  </p>
                </div>
              </div>
              <div className="reference-step">
                <span>2</span>
                <div>
                  <strong>Low-light trigger (&lt; {threshold}%)</strong>
                  <p>
                    After {status.group1RunSeconds ?? settings.group1RunSeconds}s
                    confirmation, Group 2 (CH 3+4) opens proportionally toward
                    0% closed.
                  </p>
                </div>
              </div>
              <div className="reference-step">
                <span>3</span>
                <div>
                  <strong>Interlock &amp; sensor safety</strong>
                  <p>
                    Opposing groups never energize together; direction changes
                    wait {status.groupShiftDelaySeconds ?? settings.groupShiftDelaySeconds}s.
                    On a mid-run reversal, the new group's run time is its
                    configured time minus the interrupted group's remaining
                    time, clamped to zero.
                    A sensor fault turns all relays off.
                  </p>
                </div>
              </div>
            </div>
          ) : (
            <div className="reference-content">
              <div className="gpio-row">
                <strong>D7 / GPIO 13</strong>
                <span>AUTO TOGGLE</span>
                <p>Toggles automatic sensor control.</p>
              </div>
              <div className="gpio-row">
                <strong>D6 / GPIO 12</strong>
                <span>DEPEND EQUIVALENT</span>
                <p>
                  Each press starts the next group. Press again while it is
                  running to stop early; the next press starts the opposite
                  group. When a group reaches its set time, it turns off
                  automatically and the next press is ready for the opposite
                  group.
                </p>
              </div>
              <div className="pinout-grid">
                <div><small>GROUP 1 (CH 1+2)</small><strong>D1/GPIO 5 · D2/GPIO 4</strong></div>
                <div><small>GROUP 2 (CH 3+4)</small><strong>D0/GPIO 16 · D5/GPIO 14</strong></div>
              </div>
            </div>
          )}
        </section>

        <footer>Smart Curtain IoT Project | ESP8266 Controller</footer>
      </main>
    </div>
  );
}

export default App;
