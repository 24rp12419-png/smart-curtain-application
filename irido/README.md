# Smart Curtain Render Deployment

The Render service serves both the dashboard and API over HTTPS. Dashboard API
requests and ESP8266 device requests use different bearer tokens.

## Deploy

1. Push this project to GitHub, including the root `render.yaml`.
2. In Render, create a new **Blueprint** and select this GitHub repository.
3. Deploy the `irido-smart-curtain` web service. Render generates separate
   `DEVICE_TOKEN` and `DASHBOARD_TOKEN` values.
4. Open the service's **Settings** page and copy its `onrender.com` URL.
5. In the service's **Environment** settings, retrieve the two generated token
   values. Keep them private.

The dashboard opens at the service URL and prompts for the dashboard token.
`/api/health` is public for Render's health check; all other API routes require
the appropriate token.

## Configure and flash the ESP8266

Keep the existing local `secrets.h` private. Update it locally with:

- `SERVER_BASE_URL`: the service URL from Render, beginning with `https://`.
- `DEVICE_AUTH_TOKEN`: the Render `DEVICE_TOKEN` value.
- `SERVER_ROOT_CA_CERT`: the verified root CA PEM for the service's TLS
  certificate, written as a C++ raw string literal, for example:

  ```cpp
  #define SERVER_ROOT_CA_CERT R"PEM(
  -----BEGIN CERTIFICATE-----
  ...verified root certificate...
  -----END CERTIFICATE-----
  )PEM"
  ```

Do not use `setInsecure()` or paste a leaf certificate as the root CA. The
certificate chain must be checked for the actual Render service URL before
flashing. Then compile and upload `irido.ino` to the ESP8266.

## Notes

- The ESP8266 and dashboard may use different internet connections; both only
  need internet access to reach the Render service.
- The backend keeps live telemetry and queued commands in memory. They reset
  when the free Render instance restarts or sleeps.
- Render's free service may sleep when idle, so the first request after a sleep
  can take longer to respond.
- `secrets.h`, local environment files, and credentials must never be pushed
  to GitHub.
