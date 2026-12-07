#!/bin/bash
# Refuses an XMQ image that serves files from outside its static files directory.
#
# The web interface on 18883 used to append the request path to the directory it serves, so a
# path with '..' in it read any file the process could open - and the container runs as root,
# so that was every file in it. This ran before every push since, because the fix lives in the
# .deb the image installs rather than in anything this repository builds: an image can regress
# without a single line here changing.
#
#   ./check-image.sh alexeyparshin/xmq:<version>
set -u

IMAGE=${1:?usage: check-image.sh <image>}
NAME=xmq-image-check-$$
PORT=28883

docker rm -f "$NAME" >/dev/null 2>&1
docker run -d --name "$NAME" -p "$PORT:18883" "$IMAGE" >/dev/null || exit 1
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT

wait_started() {
    for _ in $(seq 30); do
        [ "$(docker logs "$NAME" 2>&1 | grep -c "Server started")" -ge "$1" ] && return
        sleep 1
    done
}

# Set up through the REST API, the way a browser does: without an administrator password the
# configuration interface stays on the container's own loopback, where a published port - and so
# this check - cannot reach it. Initial setup restarts the server itself, so the second start is
# the one to wait for; the log survives the restart.
wait_started 1

python3 - "$PORT" <<'PY'
import json, ssl, sys, urllib.request

port = int(sys.argv[1])
ctx = ssl.create_default_context()
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE


def call(method, body, token=None):
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(
        f"https://127.0.0.1:{port}/{method}",
        data=json.dumps(body).encode(),
        headers=headers,
    )
    try:
        return json.loads(urllib.request.urlopen(req, context=ctx, timeout=10).read())
    except Exception as error:
        print(f"FAILED  {method} - {error}")
        sys.exit(1)


# Sign in as the administrator the fresh server admits with no password yet.
login = call("Login", {"username": "admin", "password": ""})
if not login.get("result", {}).get("success"):
    print("FAILED  Login - the fresh server did not admit the administrator")
    sys.exit(1)
token = login["token"]

# Initial setup gives the administrator a password, configures the server, and restarts it.
setup = call("InitialSetupControl", {
    "action": "set",
    "setup": {
        "admin_password": "ImageCheck1!",
        "cluster_password": "ImageCheck2!",
        "node_name": "image-check",
        "node_host": "localhost",
        "mqtt_port": 1883,
        "mqtt_ssl_port": 8883,
        "web_service_port": 18883,
        "redis_host": "",
        "redis_port": 0,
        "redis_database": 0,
        "redis_username": "",
        "redis_password": "",
        "database_uri": "",
    },
}, token)
if not setup.get("result", {}).get("success"):
    print("FAILED  InitialSetupControl - the server did not apply the setup")
    sys.exit(1)
PY

wait_started 2    # the log survives the restart, so the second start is the one to wait for

python3 - "$PORT" <<'PY'
import gzip, socket, ssl, sys

port = int(sys.argv[1])
ctx = ssl.create_default_context()
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE


def get(path):
    sock = ctx.wrap_socket(socket.create_connection(("127.0.0.1", port), 10))
    sock.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
    sock.settimeout(5)
    data = b""
    try:
        while True:
            chunk = sock.recv(65536)
            if not chunk:
                break
            data += chunk
    except Exception:
        pass
    sock.close()
    head, _, body = data.partition(b"\r\n\r\n")
    head = head.decode(errors="replace")
    if "gzip" in head:
        try:
            body = gzip.decompress(body)
        except Exception:
            pass
    return head, body


# curl normalises '..' away before it sends anything, so these have to go over a raw socket.
# More '..' than there are directories to climb: at the root they do nothing, so one count
# works whatever the static files directory turns out to be. Counting them exactly is how a
# probe ends up landing on a path that does not exist and passing for the wrong reason.
UP = "/.." * 8

escapes = {
    f"{UP}/etc/shadow": b"root:",
    f"{UP}/etc/passwd": b"root:x:0:0",
    f"{UP}/etc/xmq/certs/node.key": b"PRIVATE KEY",
    # Through a directory that really is in the image, not an invented one.
    f"/static{UP}/etc/passwd": b"root:x:0:0",
}

failed = False
for path, leaked in escapes.items():
    head, body = get(path)
    if leaked in body:
        print(f"FAILED  {path} - served a file from outside the static files directory")
        failed = True
    else:
        print(f"ok      {path} - {head.splitlines()[0] if head else 'no response'}")

# The web interface still has to work, or every check above passes for the wrong reason.
head, body = get("/index.html")
if b"<!doctype html" not in body.lower():
    print("FAILED  /index.html - the web interface is not served, so the checks prove nothing")
    failed = True
else:
    print("ok      /index.html - the web interface responds")

sys.exit(1 if failed else 0)
PY
