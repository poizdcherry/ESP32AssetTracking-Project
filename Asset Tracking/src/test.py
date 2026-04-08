from flask import Flask, request, jsonify
import os
import psycopg2
import numpy as np

app = Flask(__name__)

# ─── Path-loss config ─────────────────────────────────────────────────────────
# d(m) = 10 ^ ((tx_power + PL_A - rssi) / (10 * PL_N))
PL_A = -40    # RSSI-at-1m offset — tune with a tape measure in the building
PL_N = 2.7    # path-loss exponent (2.0 = free space, 2.5-3.5 = hospital)
MIN_APS_FOR_POSITION = 2


def get_db_connection():
    conn = psycopg2.connect(
        host="localhost",
        database="flask_db",
        user=os.environ['DB_USERNAME'],
        password=os.environ['DB_PASSWORD']
    )
    return conn


def rssi_to_metres(rssi: int, tx_power: int) -> float:
    """Convert RSSI (dBm) → estimated distance (metres) using log path-loss model."""
    return 10 ** ((tx_power + PL_A - rssi) / (10 * PL_N))


def trilaterate(ap_positions: list, distances: list):
    """
    Least-squares trilateration: finds the (x, y) position that minimises
    the sum of squared errors across all AP distance measurements.

    ── Why least-squares? ────────────────────────────────────────────────────
    Each AP i at known floor position (xi, yi) with estimated distance di gives:
        (x - xi)^2 + (y - yi)^2 = di^2

    This is nonlinear. We linearise by subtracting the last AP's equation
    (the "reference" AP at index N-1) from every other equation:

        2(xN - xi)*x  +  2(yN - yi)*y
            =  di^2 - dN^2 - xi^2 + xN^2 - yi^2 + yN^2

    That gives the linear system  A * p = b  where p = [x, y].
    Solve with:  p = (A^T A)^-1 A^T b  — i.e. numpy.linalg.lstsq.

    With more APs than unknowns (overdetermined), lstsq minimises the total
    squared error across all measurements automatically.

    Args:
        ap_positions: list of (x, y) tuples — floor-plan coords in metres
        distances:    list of floats         — estimated distances in metres

    Returns:
        (x, y) as floats, or None if fewer than MIN_APS_FOR_POSITION APs.
    """
    n = len(ap_positions)
    if n < MIN_APS_FOR_POSITION:
        return None

    # Use the last AP as the reference point for linearisation
    xN, yN = ap_positions[-1]
    dN = distances[-1]

    A_rows = []
    b_rows = []

    for i in range(n - 1):
        xi, yi = ap_positions[i]
        di = distances[i]

        # Coefficients for [x, y]
        A_rows.append([2 * (xN - xi), 2 * (yN - yi)])

        # Right-hand side
        b_rows.append(
            di**2 - dN**2
            - xi**2 + xN**2
            - yi**2 + yN**2
        )

    A = np.array(A_rows, dtype=float)
    b = np.array(b_rows, dtype=float)

    # lstsq handles over- and under-determined systems cleanly
    result, _, _, _ = np.linalg.lstsq(A, b, rcond=None)
    return float(result[0]), float(result[1])


def lookup_ap_locations(conn, bssids: list) -> dict:
    """
    Fetch floor coords and TX power for the given BSSIDs from the ap_locations table.
    Only returns APs that have x and y set (i.e. have been physically mapped).
    Returns: {bssid: {'x': float, 'y': float, 'tx_power': int}}
    """
    if not bssids:
        return {}
    cur = conn.cursor()
    cur.execute(
        """
        SELECT bssid, x, y, tx_power
        FROM ap_locations
        WHERE bssid = ANY(%s) AND x IS NOT NULL AND y IS NOT NULL
        """,
        (bssids,)
    )
    rows = cur.fetchall()
    cur.close()
    return {row[0]: {'x': row[1], 'y': row[2], 'tx_power': row[3]} for row in rows}


@app.route('/submit', methods=['POST'])
def submit_form():
    """
    Handle submission of asset tracker data from an ESP32 device.

    Expected form fields:
      bssids[]           — list of BSSID strings (strongest AP first)
      signal_strengths[] — list of RSSI values in dBm (same order)
      uuid               — device UUID string
      in_use             — 'true' or 'false'

    The server looks up each BSSID in ap_locations, computes distance from
    RSSI using the path-loss model, then runs least-squares trilateration
    to estimate the device's floor position (est_x, est_y in metres).
    """
    data = request.form
    if not (data.getlist('bssids[]') and data.getlist('signal_strengths[]')
            and data.get('uuid') and data.get('in_use')):
        return 'Missing fields', 400

    bssids           = data.getlist('bssids[]')
    signal_strengths = [int(s) for s in data.getlist('signal_strengths[]')]
    uuid             = data.get('uuid')
    in_use           = data.get('in_use') == 'true'

    conn = get_db_connection()

    # ── Trilateration ──────────────────────────────────────────────────────────
    ap_info = lookup_ap_locations(conn, bssids)

    ap_positions = []
    distances    = []
    for bssid, rssi in zip(bssids, signal_strengths):
        if bssid in ap_info:
            info = ap_info[bssid]
            ap_positions.append((info['x'], info['y']))
            distances.append(rssi_to_metres(rssi, info['tx_power']))

    position = trilaterate(ap_positions, distances)   # (x, y) metres or None
    est_x = position[0] if position else None
    est_y = position[1] if position else None

    # ── Persist ────────────────────────────────────────────────────────────────
    cur = conn.cursor()
    cur.execute(
        '''INSERT INTO asset_tracker (uuid, bssids, signal_strengths, in_use, est_x, est_y)
           VALUES (%s, %s, %s, %s, %s, %s)
           ON CONFLICT (uuid) DO UPDATE SET
               bssids           = EXCLUDED.bssids,
               signal_strengths = EXCLUDED.signal_strengths,
               in_use           = EXCLUDED.in_use,
               est_x            = EXCLUDED.est_x,
               est_y            = EXCLUDED.est_y,
               updated_at       = NOW()''',
        (uuid, bssids, signal_strengths, in_use, est_x, est_y)
    )
    conn.commit()
    cur.close()
    conn.close()

    response = {'status': 'ok'}
    if position:
        response['est_x'] = round(est_x, 2)
        response['est_y'] = round(est_y, 2)
    return jsonify(response), 200


@app.route('/devices', methods=['GET'])
def get_devices():
    """Return all tracked devices with their last known positions."""
    conn = get_db_connection()
    cur = conn.cursor()
    cur.execute(
        "SELECT uuid, est_x, est_y, in_use, updated_at FROM asset_tracker"
    )
    rows = cur.fetchall()
    cur.close()
    conn.close()
    return jsonify([{
        'uuid':       row[0],
        'est_x':      row[1],
        'est_y':      row[2],
        'in_use':     row[3],
        'updated_at': str(row[4]),
    } for row in rows])


@app.route('/location/<uuid>', methods=['GET'])
def get_location(uuid):
    """Return the last known floor position of a tracked device."""
    conn = get_db_connection()
    cur = conn.cursor()
    cur.execute(
        "SELECT est_x, est_y, in_use, updated_at FROM asset_tracker WHERE uuid = %s",
        (uuid,)
    )
    row = cur.fetchone()
    cur.close()
    conn.close()

    if not row:
        return jsonify({'error': 'Device not found'}), 404

    return jsonify({
        'uuid':       uuid,
        'est_x':      row[0],
        'est_y':      row[1],
        'in_use':     row[2],
        'updated_at': str(row[3]),
    })
