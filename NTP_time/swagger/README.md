# NTP_time Swagger UI

Local Swagger UI for the clock's REST API (`openapi.yaml`). The spec is the API reference:
each operation has its request examples, responses and error strings.

## Run

```sh
./serve.sh          # serves on port 8099
```

Then open http://127.0.0.1:8099 in a browser. Pass another port as an argument to use
it instead, for example `./serve.sh 9000`.

Swagger UI loads its CSS and JavaScript from a CDN (`swagger-ui-dist@5`), so the PC needs
internet access on first load. The spec itself is local.

## Troubleshooting

### Port 8099 already in use (leftover Swagger server)

If `./serve.sh` fails because the port is taken, an earlier server is still running. Find it:

```sh
ss -tulpn | grep :8099
```

In the output, `users:(("python3",pid=12345,fd=3))` shows the program and its PID. The `-p`
column only lists processes you own. The server started by `./serve.sh` runs as your user,
so no `sudo` is needed.

Stop it with the PID from that line:

```sh
kill 12345
```

Use `kill -9 12345` only if the process does not exit. Run `ss -tulpn | grep :8099` again.
No output means the port is free, so start the server with `./serve.sh` again.

## Choose the device

The `host` field in the server selector takes either:

- the mDNS name `esp8266clock.local` (the default), or
- the device IP, for example `192.168.1.78`. The IP is printed on the serial monitor at
  connect (`WiFi connected, IP ...`) and scrolled on the display.

If the name does not resolve on your PC, use the IP.

## CORS requirement

The UI runs in the browser, so the browser calls the device from another origin
(`http://127.0.0.1:8099`). The browser only does this if the device answers the CORS
preflight (`OPTIONS`) request. The firmware must send CORS headers for that: a 2xx for
the preflight, plus `Access-Control-Allow-*` headers.

The firmware answers it (verified on the device) with a 204 and `Access-Control-Allow-Methods: GET, POST, OPTIONS`,
`Access-Control-Allow-Headers: Content-Type`, `Access-Control-Max-Age: 86400`, and
`Access-Control-Allow-Origin: *` on every response.

Check the device with:

```sh
curl -i -X OPTIONS http://esp8266clock.local/settz -H 'Origin: http://127.0.0.1:8099' -H 'Access-Control-Request-Method: POST' -H 'Access-Control-Request-Headers: content-type'
```

It must return a 2xx status with the `Access-Control-Allow-*` headers. If it returns 405
or times out, the firmware without CORS is still on the device. Use the IP in place of the
name if the name does not resolve.

## Safety

The API has no authentication. Anyone on the LAN can change the timezone, the display
format or the brightness, and can start the font test, so keep the device on the local
network and do not port-forward it. The WiFi setup endpoints (the "Setup hotspot" tag) only
answer on the setup hotspot, which is open only while FLASH is held for 3 s (password on the display).

Brightness on USB power: keep `POST /setbrightness` at 0 to 4 when the clock is powered
from a USB port. Higher levels with many lit pixels can exceed the ~500 mA a USB port
supplies. Use a separate 5 V 2 A supply, with its GND joined to the ESP8266's GND, for
higher brightness. The font test (`POST /testfont`) lights the most LEDs at step 18.
