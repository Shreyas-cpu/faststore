# Deploying FastStore

FastStore deliberately omits TLS and binds to `127.0.0.1` by default. In production, run it behind a reverse proxy such as Nginx for HTTPS termination, and supply `FASTSTORE_TOKEN` via an environment file rather than command-line arguments or unit files.

## 1. systemd Service (Recommended on Linux Hosts)

1. Build and install the Release binary:

   ```bash
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFASTSTORE_BUILD_TESTS=OFF
   cmake --build build --parallel
   sudo install -m 0755 build/faststore /usr/local/bin/faststore
   sudo install -D -m 0644 demo/index.html /usr/local/share/faststore/index.html
   ```

2. Create the environment file with a generated bearer token (`0600`, owned by root):

   ```bash
   sudo install -d -m 0755 /etc/faststore
   printf 'FASTSTORE_TOKEN=%s\n' "$(openssl rand -hex 32)" | sudo tee /etc/faststore/faststore.env >/dev/null
   sudo chmod 0600 /etc/faststore/faststore.env
   ```

3. Install and verify the hardened unit from [`faststore.service`](faststore.service):

   ```bash
   sudo install -m 0644 deploy/faststore.service /etc/systemd/system/faststore.service
   systemd-analyze verify /etc/systemd/system/faststore.service
   sudo systemctl daemon-reload
   sudo systemctl enable --now faststore
   ```

   `DynamicUser=yes` and `StateDirectory=faststore` cause systemd to manage `/var/lib/faststore` with `0700` permissions automatically.

## 2. Nginx HTTPS Reverse Proxy

[`nginx.conf`](nginx.conf) provides an HTTPS proxy configuration for `127.0.0.1:8080`:

- **Keep-alive**: Uses `proxy_http_version 1.1`, `proxy_set_header Connection ""`, and an `upstream` `keepalive` pool.
- **Streaming uploads**: Sets `proxy_request_buffering off` so large `PUT` bodies go straight to FastStore without Nginx buffering them to temporary disk files first.
- **Size and timeout limits**: Sets `client_max_body_size 16G` (matching FastStore's default `--max-upload-bytes`) and `3600s` proxy timeouts for large transfers.
- **Metrics isolation**: Denies external requests to `/metrics`; scrape `http://127.0.0.1:8080/metrics` from the host instead.

Copy [`nginx.conf`](nginx.conf) to `/etc/nginx/conf.d/faststore.conf`, update `server_name` and the TLS certificate paths, test with `sudo nginx -t`, and reload Nginx.

## 3. Docker

Build the multi-stage image from the repository root using [`Dockerfile`](Dockerfile):

```bash
docker build -f deploy/Dockerfile -t faststore:latest .
```

Create a `.env` file (never commit it) containing `FASTSTORE_TOKEN`, then run with a named volume and bind the published port to localhost if Nginx runs on the host:

```bash
docker run -d \
  --name faststore \
  --restart unless-stopped \
  --env-file .env \
  -p 127.0.0.1:8080:8080 \
  -v faststore_data:/var/lib/faststore \
  faststore:latest
```

The container runs as a non-root `faststore` user and includes a `HEALTHCHECK` against `GET /health`.
