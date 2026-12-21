-- QueueLess SQLite Database Schema
-- Matches auto-migration & seed logic in backend/src/database.c

CREATE TABLE IF NOT EXISTS services (
    code TEXT PRIMARY KEY,
    prefix TEXT NOT NULL UNIQUE,
    name TEXT NOT NULL,
    description TEXT NOT NULL,
    base_avg_minutes INTEGER NOT NULL DEFAULT 3,
    active_counters INTEGER NOT NULL DEFAULT 1,
    paused INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS students (
    number INTEGER PRIMARY KEY,
    token TEXT NOT NULL,
    active INTEGER NOT NULL,          -- 0 = cancelled, 1 = waiting, 2 = served, 3 = skipped
    service_code TEXT NOT NULL DEFAULT 'general',
    service_seq INTEGER NOT NULL DEFAULT 0,
    joined_at INTEGER NOT NULL DEFAULT 0,
    served_at INTEGER NOT NULL DEFAULT 0,
    counter_id INTEGER NOT NULL DEFAULT 0,
    owner_user_id INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    email TEXT NOT NULL UNIQUE,
    password_hash TEXT NOT NULL,      -- pbkdf2_sha256$<iter>$<saltHex>$<hashHex>
    role TEXT NOT NULL DEFAULT 'student',
    created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS sessions (
    token_hash TEXT PRIMARY KEY,      -- SHA-256 hex of raw random session token
    user_id INTEGER NOT NULL,
    created_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS audit_logs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    created_at INTEGER NOT NULL,
    actor TEXT NOT NULL,
    action TEXT NOT NULL,
    service_code TEXT NOT NULL DEFAULT '',
    token TEXT NOT NULL DEFAULT '',
    details TEXT NOT NULL DEFAULT ''
);

-- Stores legacy pause flag and persistent HMAC signing secret
CREATE TABLE IF NOT EXISTS queue_settings (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

INSERT OR IGNORE INTO services (code, prefix, name, description, base_avg_minutes, active_counters, paused) VALUES
    ('general', 'QL', 'General Campus Queue',  'Unified queue for legacy QL tokens and quick requests.', 3, 1, 0),
    ('canteen', 'CN', 'Campus Canteen',        'Order pickup and food counter queue.',                  2, 2, 0),
    ('xerox',   'XR', 'Xerox & Printing Shop', 'Document printing, binding, and photocopy desk.',       4, 1, 0),
    ('admin',   'AD', 'Admin Office',          'Certificates, ID cards, and student inquiries.',        5, 1, 0),
    ('library', 'LB', 'Library Desk',          'Book issue, return, and clearance counter.',            2, 1, 0);

-- ============================================================================
-- Smart Canteen Waiting-Time Engine Tables (CANTEEN ONLY)
-- Small-canteen single workflow: NO dine-in/takeaway, NO table management.
-- Matches auto-migration & seed logic in backend/src/canteen.c
-- ============================================================================

CREATE TABLE IF NOT EXISTS canteen_stations (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL UNIQUE,
    code TEXT NOT NULL UNIQUE,
    available INTEGER NOT NULL DEFAULT 1
);

CREATE TABLE IF NOT EXISTS canteen_chefs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL UNIQUE,
    station_id INTEGER NOT NULL DEFAULT 0,
    available INTEGER NOT NULL DEFAULT 1,
    FOREIGN KEY (station_id) REFERENCES canteen_stations(id)
);

CREATE TABLE IF NOT EXISTS canteen_menu (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL UNIQUE,
    category TEXT NOT NULL,
    price REAL NOT NULL,
    available INTEGER NOT NULL DEFAULT 1,
    station_id INTEGER NOT NULL,
    individual_prep_min REAL NOT NULL,
    batch_prep_min REAL NOT NULL,
    max_batch_capacity INTEGER NOT NULL DEFAULT 1,
    extra_qty_min REAL NOT NULL DEFAULT 1.0,
    max_batch_hold_min REAL NOT NULL DEFAULT 3.0,
    FOREIGN KEY (station_id) REFERENCES canteen_stations(id)
);

CREATE TABLE IF NOT EXISTS canteen_orders (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    token TEXT NOT NULL UNIQUE,
    service_seq INTEGER NOT NULL,
    status TEXT NOT NULL DEFAULT 'waiting',      -- 'waiting' | 'preparing' | 'ready' | 'served' | 'skipped' | 'cancelled'
    total_price REAL NOT NULL DEFAULT 0,
    placed_at INTEGER NOT NULL,
    prep_started_at INTEGER NOT NULL DEFAULT 0,
    actual_ready_at INTEGER NOT NULL DEFAULT 0,
    served_at INTEGER NOT NULL DEFAULT 0,
    predicted_prep_min REAL NOT NULL DEFAULT 0,
    predicted_food_ready_at INTEGER NOT NULL DEFAULT 0,
    batch_savings_min REAL NOT NULL DEFAULT 0,
    blocked_reason TEXT NOT NULL DEFAULT ''
);

CREATE TABLE IF NOT EXISTS canteen_order_items (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id INTEGER NOT NULL,
    menu_item_id INTEGER NOT NULL,
    item_name TEXT NOT NULL,
    category TEXT NOT NULL,
    unit_price REAL NOT NULL,
    quantity INTEGER NOT NULL,
    station_id INTEGER NOT NULL,
    FOREIGN KEY (order_id) REFERENCES canteen_orders(id) ON DELETE CASCADE,
    FOREIGN KEY (menu_item_id) REFERENCES canteen_menu(id)
);

CREATE TABLE IF NOT EXISTS canteen_tasks (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    station_id INTEGER NOT NULL,
    chef_id INTEGER NOT NULL DEFAULT 0,
    menu_item_id INTEGER NOT NULL,
    item_name TEXT NOT NULL,
    tokens_csv TEXT NOT NULL,
    total_quantity INTEGER NOT NULL,
    is_batch INTEGER NOT NULL DEFAULT 0,
    naive_duration_min REAL NOT NULL,
    planned_duration_min REAL NOT NULL,
    batch_savings_min REAL NOT NULL DEFAULT 0,
    start_at INTEGER NOT NULL,
    end_at INTEGER NOT NULL,
    task_status TEXT NOT NULL DEFAULT 'upcoming' -- 'active' | 'upcoming' | 'blocked'
);

CREATE TABLE IF NOT EXISTS canteen_status_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id INTEGER NOT NULL,
    token TEXT NOT NULL,
    from_status TEXT NOT NULL,
    to_status TEXT NOT NULL,
    changed_by TEXT NOT NULL,
    changed_at INTEGER NOT NULL,
    FOREIGN KEY (order_id) REFERENCES canteen_orders(id) ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS canteen_prep_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id INTEGER NOT NULL,
    token TEXT NOT NULL,
    menu_item_id INTEGER NOT NULL,
    item_name TEXT NOT NULL,
    station_id INTEGER NOT NULL,
    quantity INTEGER NOT NULL,
    is_batch INTEGER NOT NULL DEFAULT 0,
    predicted_prep_min REAL NOT NULL,
    actual_prep_min REAL NOT NULL,
    error_min REAL NOT NULL,
    recorded_at INTEGER NOT NULL
);
