import sqlite3
import math
import hashlib
import hmac
import secrets
import json
import os
from datetime import datetime
from flask import Flask, request, jsonify

app = Flask(__name__)
DB_FILE = "wardrive_dungeon.db"
SALT_FILE = ".ssid_salt"  # gitignore this file — local secret, never commit

# ==========================================
# SSID PRIVACY: SALTED HASHING
# ==========================================
# Neighbors' real SSIDs never touch the DB or the Web UI in cleartext.
# The salt is generated once, stored locally (never committed), and
# reused across restarts so the same network always hashes the same way.

def get_or_create_salt():
    if os.path.exists(SALT_FILE):
        with open(SALT_FILE, "rb") as f:
            return f.read()
    salt = secrets.token_bytes(32)
    with open(SALT_FILE, "wb") as f:
        f.write(salt)
    return salt

SSID_SALT = get_or_create_salt()

def hash_ssid(ssid):
    """Salted HMAC-SHA256 of an SSID, truncated for display.
    Deterministic per-salt so repeat sightings of the same network
    still dedupe/display consistently without revealing the real name.
    """
    if not ssid:
        ssid = "HIDDEN_SSID"
    digest = hmac.new(SSID_SALT, ssid.encode("utf-8"), hashlib.sha256).hexdigest()
    return f"NET-{digest[:12]}"

# ==========================================
# 1. GAME ENGINE CONFIGURATION & TABLES
# ==========================================

STEPS_PER_MILE = 2112  # Average ~2.5 ft stride
METERS_TO_MILES = 0.000621371

MONSTER_PREFIXES = ["Ancient", "Corrupted", "Spectral", "Overclocked", "Rogue", "Shadow", "Quantum", "Volt"]
MONSTER_TYPES = ["Golem", "Construct", "Mimic", "Hydra", "Demon", "Elemental", "Cyber-Lich", "Sentry"]

ACHIEVEMENTS = {
    "FIRST_BLOOD": {
        "title": "FIRST CONTACT",
        "desc": "Slain your very first router entity in the wild.",
        "xp_reward": 100,
        "gold_reward": 50,
        "check": lambda total_aps, miles, steps, open_aps: total_aps >= 1
    },
    "MIMIC_HUNTER": {
        "title": "MIMIC SLAYER",
        "desc": "Looted 5 Open / Unencrypted networks.",
        "xp_reward": 250,
        "gold_reward": 150,
        "check": lambda total_aps, miles, steps, open_aps: open_aps >= 5
    },
    "FIRST_STEPS": {
        "title": "JOURNEY BEGINS",
        "desc": "Walked over 1,000 steps on an expedition.",
        "xp_reward": 200,
        "gold_reward": 100,
        "check": lambda total_aps, miles, steps, open_aps: steps >= 1000
    },
    "STREET_STALKER": {
        "title": "STREET STALKER",
        "desc": "Walked 1.0 Mile through the digital dungeon.",
        "xp_reward": 500,
        "gold_reward": 250,
        "check": lambda total_aps, miles, steps, open_aps: miles >= 1.0
    },
    "CENTURION": {
        "title": "HYDRA CLEARER",
        "desc": "Logged 100 unique BSSID entities.",
        "xp_reward": 1000,
        "gold_reward": 500,
        "check": lambda total_aps, miles, steps, open_aps: total_aps >= 100
    }
}

# ==========================================
# 2. DATABASE INITIALIZATION
# ==========================================

def get_db_connection():
    conn = sqlite3.connect(DB_FILE, check_same_thread=False)
    conn.row_factory = sqlite3.Row
    return conn

def init_db():
    conn = get_db_connection()
    c = conn.cursor()

    c.execute('''CREATE TABLE IF NOT EXISTS dungeon_log (
                 bssid TEXT PRIMARY KEY, 
                 essid TEXT, 
                 monster_name TEXT, 
                 entity_type TEXT,
                 security TEXT,
                 lat REAL, 
                 lon REAL, 
                 first_seen TIMESTAMP)''')

    c.execute('''CREATE TABLE IF NOT EXISTS hero_stats (
                 id INTEGER PRIMARY KEY, 
                 xp INTEGER, 
                 gold INTEGER, 
                 total_distance_m REAL, 
                 total_steps INTEGER,
                 last_lat REAL, 
                 last_lon REAL)''')

    c.execute('''INSERT OR IGNORE INTO hero_stats (id, xp, gold, total_distance_m, total_steps, last_lat, last_lon) 
                 VALUES (1, 0, 0, 0.0, 0, 0.0, 0.0)''')

    c.execute('''CREATE TABLE IF NOT EXISTS unlocked_achievements (
                 id TEXT PRIMARY KEY, 
                 unlocked_at TIMESTAMP)''')

    conn.commit()
    conn.close()

# ==========================================
# 3. HELPER & MATH ENGINE FUNCTIONS
# ==========================================

def calculate_level(xp):
    if xp <= 0:
        return 1
    return int((xp / 100) ** (1 / 1.5)) + 1

def generate_monster(bssid, security):
    if security == 'OPEN':
        return {"name": "Unlocked Treasure Chest", "type": "CHEST", "bonus_xp": 100, "gold": 50}
    
    hash_val = int(hashlib.md5(bssid.encode()).hexdigest(), 16)
    prefix = MONSTER_PREFIXES[hash_val % len(MONSTER_PREFIXES)]
    m_type = MONSTER_TYPES[(hash_val >> 4) % len(MONSTER_TYPES)]
    
    return {
        "name": f"{prefix} {m_type}",
        "type": "MONSTER",
        "bonus_xp": 50 + (hash_val % 30),
        "gold": (hash_val % 20) + 5
    }

def calculate_walk_delta(last_lat, last_lon, new_lat, new_lon):
    if last_lat == 0.0 or last_lon == 0.0 or new_lat == 0.0 or new_lon == 0.0:
        return 0.0, 0, 0.0

    R = 6371000
    phi1, phi2 = math.radians(last_lat), math.radians(new_lat)
    delta_phi = math.radians(new_lat - last_lat)
    delta_lambda = math.radians(new_lon - last_lon)

    a = math.sin(delta_phi / 2)**2 + math.cos(phi1) * math.cos(phi2) * math.sin(delta_lambda / 2)**2
    meters_walked = R * 2 * math.atan2(math.sqrt(a), math.sqrt(1 - a))

    if meters_walked < 3.0 or meters_walked > 150.0:
        return 0.0, 0, 0.0

    miles_gained = meters_walked * METERS_TO_MILES
    steps_gained = int(miles_gained * STEPS_PER_MILE)

    return meters_walked, steps_gained, miles_gained

def evaluate_achievements(conn, total_aps, miles, steps, open_aps):
    c = conn.cursor()
    unlocked_banner = None

    for ach_id, ach_data in ACHIEVEMENTS.items():
        c.execute("SELECT id FROM unlocked_achievements WHERE id = ?", (ach_id,))
        if not c.fetchone():
            if ach_data["check"](total_aps, miles, steps, open_aps):
                c.execute("INSERT INTO unlocked_achievements VALUES (?, datetime('now'))", (ach_id,))
                conn.commit()
                unlocked_banner = {
                    "id": ach_id,
                    "title": ach_data["title"],
                    "desc": ach_data["desc"],
                    "reward_xp": ach_data["xp_reward"],
                    "reward_gold": ach_data["gold_reward"]
                }
                break

    return unlocked_banner

# ==========================================
# 4. DASHBOARD & API ENDPOINTS
# ==========================================

@app.route('/')
def home_dashboard():
    """ Visual Web Dashboard with Entity Explorer """
    return """
    <!DOCTYPE html>
    <html>
    <head>
        <title>CYD Crawler HUD</title>
        <style>
            body { background: #0d0f12; color: #00ffcc; font-family: 'Courier New', monospace; padding: 25px; }
            .card { border: 2px solid #00ffcc; padding: 20px; border-radius: 8px; max-width: 700px; background: #16191e; box-shadow: 0 0 15px rgba(0, 255, 204, 0.2); margin-bottom: 20px; }
            h1 { margin-top: 0; color: #ff0055; text-shadow: 0 0 5px #ff0055; }
            .stat { font-size: 1.1em; margin: 8px 0; }
            .val { color: #fff; font-weight: bold; }
            table { width: 100%; border-collapse: collapse; margin-top: 15px; }
            th, td { border: 1px solid #00ffcc; padding: 8px; text-align: left; font-size: 0.85em; }
            th { background-color: #00ffcc; color: #0d0f12; }
            tr:nth-child(even) { background-color: #1c2128; }
            .sec-open { color: #ffcc00; font-weight: bold; }
            .sec-locked { color: #00ffcc; }
        </style>
    </head>
    <body>
        <div class="card">
            <h1>CYD CRAWLER HQ</h1>
            <hr border-color="#00ffcc">
            <div class="stat">LEVEL: <span id="level" class="val">--</span></div>
            <div class="stat">TOTAL XP: <span id="xp" class="val">--</span></div>
            <div class="stat">GOLD: <span id="gold" class="val">--</span></div>
            <div class="stat">ENTITIES SLAIN: <span id="entities" class="val">--</span></div>
            <div class="stat">DISTANCE: <span id="dist" class="val">--</span> mi (<span id="steps" class="val">--</span> steps)</div>
        </div>

        <div class="card">
            <h2>DISCOVERED ENTITIES (DUNGEON LOG)</h2>
            <table>
                <thead>
                    <tr>
                        <th>BSSID / MAC</th>
                        <th>SSID / NAME</th>
                        <th>MONSTER / ENTITY</th>
                        <th>SECURITY</th>
                        <th>FIRST SEEN</th>
                    </tr>
                </thead>
                <tbody id="entity-list">
                    <tr><td colspan="5">Loading dungeon entities...</td></tr>
                </tbody>
            </table>
        </div>

        <script>
            async function updateDashboard() {
                try {
                    // 1. Fetch Stats
                    let resStats = await fetch('/api/v1/stats');
                    let dataStats = await resStats.json();
                    document.getElementById('level').innerText = dataStats.hero_level;
                    document.getElementById('xp').innerText = dataStats.xp;
                    document.getElementById('gold').innerText = dataStats.gold;
                    document.getElementById('entities').innerText = dataStats.total_entities_slain;
                    document.getElementById('dist').innerText = dataStats.total_miles;
                    document.getElementById('steps').innerText = dataStats.total_steps;

                    // 2. Fetch Entity List
                    let resEntities = await fetch('/api/v1/entities');
                    let entities = await resEntities.json();
                    let rows = '';
                    
                    entities.forEach(item => {
                        let secClass = item.security === 'OPEN' ? 'sec-open' : 'sec-locked';
                        rows += `<tr>
                            <td>${item.bssid}</td>
                            <td>${item.essid}</td>
                            <td>${item.monster_name}</td>
                            <td class="${secClass}">${item.security}</td>
                            <td>${item.first_seen}</td>
                        </tr>`;
                    });
                    document.getElementById('entity-list').innerHTML = rows || '<tr><td colspan="5">No entities logged yet. Get crawling!</td></tr>';

                } catch(e) { console.error(e); }
            }

            updateDashboard();
            setInterval(updateDashboard, 3000); // Live refresh every 3s
        </script>
    </body>
    </html>
    """

@app.route('/upload', methods=['POST'])
def handle_cyd_offload():
    if 'file' in request.files:
        uploaded_file = request.files['file']
        if uploaded_file.filename != '':
            # Stream and process in-memory only — never write the raw
            # upload to disk. Raw SSIDs would otherwise sit in plaintext
            # in UPLOAD_DIR even though the DB stores hashed values.
            lines_processed = 0
            raw_bytes = uploaded_file.read()
            text = raw_bytes.decode('utf-8', errors='ignore')

            for line in text.splitlines():
                line = line.strip()
                if not line:
                    continue
                try:
                    payload = json.loads(line)
                    process_payload_data(payload)
                    lines_processed += 1
                except json.JSONDecodeError:
                    continue

            return jsonify({"status": "success", "message": f"Processed {lines_processed} records."}), 200

    data = request.get_json(silent=True)
    if data:
        result = process_payload_data(data)
        return jsonify(result), 200

    return jsonify({"status": "error", "message": "No valid data received."}), 400


@app.route('/api/v1/scan', methods=['POST'])
def process_scan():
    data = request.json or {}
    result = process_payload_data(data)
    return jsonify(result)


def process_payload_data(data):
    lat = data.get('lat', 0.0)
    lon = data.get('lon', 0.0)
    networks = data.get('networks', [])

    if not networks and ('bssid' in data or 'mac' in data):
        networks = [data]

    conn = get_db_connection()
    c = conn.cursor()

    c.execute("SELECT xp, gold, total_distance_m, total_steps, last_lat, last_lon FROM hero_stats WHERE id = 1")
    row = c.fetchone()
    xp, gold, total_dist_m, total_steps, last_lat, last_lon = row['xp'], row['gold'], row['total_distance_m'], row['total_steps'], row['last_lat'], row['last_lon']

    m_gained, steps_gained, miles_gained = calculate_walk_delta(last_lat, last_lon, lat, lon)
    if m_gained > 0:
        total_dist_m += m_gained
        total_steps += steps_gained
        xp += int(steps_gained * 0.1)
        last_lat, last_lon = lat, lon
    elif last_lat == 0.0 and lat != 0.0:
        last_lat, last_lon = lat, lon

    if 'steps' in data and data['steps'] > total_steps:
        total_steps = data['steps']

    dungeon_floor = int(total_dist_m / 500) + 1
    new_entities = 0
    latest_event = "Searching the mist..."

    for net in networks:
        bssid = net.get('bssid') or net.get('mac')
        raw_essid = net.get('essid') or net.get('ssid', 'Unknown Signal')
        essid = hash_ssid(raw_essid)  # never store/display the real SSID
        sec = net.get('security', 'SECURE')

        if not bssid:
            continue

        c.execute("SELECT bssid FROM dungeon_log WHERE bssid = ?", (bssid,))
        if not c.fetchone():
            # Monster identity is keyed off the BSSID only, so hashing the
            # SSID here has no effect on gameplay/dedup logic.
            encounter = generate_monster(bssid, sec)
            c.execute("""INSERT INTO dungeon_log 
                         (bssid, essid, monster_name, entity_type, security, lat, lon, first_seen) 
                         VALUES (?, ?, ?, ?, ?, ?, ?, datetime('now'))""",
                      (bssid, essid, encounter['name'], encounter['type'], sec, lat, lon))
            
            xp += encounter['bonus_xp']
            gold += encounter['gold']
            new_entities += 1
            latest_event = f"SLAIN: {encounter['name']} ({essid})"

    c.execute("SELECT COUNT(*) FROM dungeon_log")
    total_aps = c.fetchone()[0]

    c.execute("SELECT COUNT(*) FROM dungeon_log WHERE security = 'OPEN'")
    open_aps = c.fetchone()[0]

    total_miles = total_dist_m * METERS_TO_MILES

    achievement_unlocked = evaluate_achievements(conn, total_aps, total_miles, total_steps, open_aps)
    if achievement_unlocked:
        xp += achievement_unlocked["reward_xp"]
        gold += achievement_unlocked["reward_gold"]

    c.execute("""UPDATE hero_stats 
                 SET xp = ?, gold = ?, total_distance_m = ?, total_steps = ?, last_lat = ?, last_lon = ? 
                 WHERE id = 1""",
              (xp, gold, total_dist_m, total_steps, last_lat, last_lon))
    conn.commit()
    conn.close()

    hero_level = calculate_level(xp)

    return {
        "status": "ok",
        "hero_level": hero_level,
        "total_xp": xp,
        "gold": gold,
        "dungeon_floor": dungeon_floor,
        "distance_miles": round(total_miles, 2),
        "total_steps": total_steps,
        "new_entities": new_entities,
        "total_entities": total_aps,
        "latest_event": latest_event,
        "achievement_unlocked": achievement_unlocked
    }


@app.route('/api/v1/stats', methods=['GET'])
def get_stats():
    conn = get_db_connection()
    c = conn.cursor()
    c.execute("SELECT xp, gold, total_distance_m, total_steps FROM hero_stats WHERE id = 1")
    row = c.fetchone()
    xp, gold, total_dist_m, total_steps = row['xp'], row['gold'], row['total_distance_m'], row['total_steps']
    
    c.execute("SELECT COUNT(*) FROM dungeon_log")
    total_aps = c.fetchone()[0]
    conn.close()

    total_miles = total_dist_m * METERS_TO_MILES
    return jsonify({
        "hero_level": calculate_level(xp),
        "xp": xp,
        "gold": gold,
        "total_steps": total_steps,
        "total_miles": round(total_miles, 2),
        "total_entities_slain": total_aps
    })

@app.route('/api/v1/entities', methods=['GET'])
def get_entities():
    """ Returns a list of all discovered APs and BLE devices """
    conn = get_db_connection()
    c = conn.cursor()
    c.execute("SELECT bssid, essid, monster_name, entity_type, security, first_seen FROM dungeon_log ORDER BY first_seen DESC")
    rows = c.fetchall()
    conn.close()

    entities = []
    for r in rows:
        entities.append({
            "bssid": r["bssid"],
            "essid": r["essid"],
            "monster_name": r["monster_name"],
            "entity_type": r["entity_type"],
            "security": r["security"],
            "first_seen": r["first_seen"]
        })

    return jsonify(entities)


# ==========================================
# 5. SERVER ENTRYPOINT
# ==========================================

if __name__ == '__main__':
    init_db()
    print("[*] Wardrive Dungeon Crawler Backend initialized.")
    print("[*] Listening on localhost only (127.0.0.1:5000)")
    # debug=True enables the Werkzeug interactive debugger, which is a
    # remote-code-execution risk on any interface reachable by others.
    # If you need LAN access (e.g. CYD talking to a different host on
    # your network), bind a specific trusted interface instead of 0.0.0.0,
    # and keep debug=False outside active local development.
    app.run(host='127.0.0.1', port=5000, debug=False)