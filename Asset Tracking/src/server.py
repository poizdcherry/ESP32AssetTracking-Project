import os
import hmac
from datetime import datetime, timezone
from flask import Flask, request, jsonify

app = Flask(__name__)

API_KEY = os.environ.get("API_KEY")
if not API_KEY:
    raise RuntimeError("Set the API_KEY environment variable before starting the server")


@app.route("/api", methods=["POST"])
def receive_data():
    # --- authenticate ---
    auth = request.headers.get("Authorization", "")
    if not auth.startswith("Bearer "):
        return jsonify({"error": "unauthorized"}), 401
    token = auth[7:]
    if not hmac.compare_digest(token, API_KEY):
        return jsonify({"error": "unauthorized"}), 401

    # --- validate payload ---
    data = request.get_json(silent=True)
    if not data:
        return jsonify({"error": "invalid json"}), 400

    device_id = data.get("device_id")
    zone = data.get("zone")
    if not isinstance(device_id, str) or not isinstance(zone, str):
        return jsonify({"error": "missing or invalid device_id / zone"}), 400

    top_aps = data.get("top_aps", [])
    uptime_ms = data.get("uptime_ms", 0)

    # --- process (print for now; swap for a database in production) ---
    ts = datetime.now(timezone.utc).isoformat()
    ap_summary = ", ".join(
        f"{ap.get('bssid', '?')}({ap.get('rssi', '?')})" for ap in top_aps
    )
    print(f"[{ts}] {device_id} | zone={zone} | aps=[{ap_summary}] | uptime={uptime_ms}ms")

    return jsonify({"status": "ok"}), 200

# run the server
# npm install
# run dev
# localhost:3000/api

if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000, debug=True)
