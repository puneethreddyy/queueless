-- ============================================================================
-- QueueLess — Hardened PostgreSQL 17 Schema (Supabase Free Compatible)
--
-- Security posture:
--   - RLS enabled on EVERY table in public schema with zero anon/authenticated
--     policies, blocking Supabase's auto-exposed Data REST API completely.
--   - All database access runs exclusively through the C11 + libpq backend
--     connecting over TLS (sslmode=require) via Supavisor IPv4 pooler.
--   - Small-college-canteen single workflow (no dine-in/takeaway, no tables).
-- ============================================================================

CREATE TABLE IF NOT EXISTS services (
    code TEXT PRIMARY KEY,
    prefix TEXT NOT NULL UNIQUE,
    name TEXT NOT NULL,
    description TEXT NOT NULL,
    base_avg_minutes INTEGER NOT NULL DEFAULT 3 CHECK (base_avg_minutes >= 1),
    active_counters INTEGER NOT NULL DEFAULT 1 CHECK (active_counters BETWEEN 1 AND 10),
    paused INTEGER NOT NULL DEFAULT 0 CHECK (paused IN (0, 1))
);

CREATE TABLE IF NOT EXISTS students (
    number INTEGER PRIMARY KEY,
    token TEXT NOT NULL UNIQUE,
    active INTEGER NOT NULL CHECK (active IN (0, 1, 2, 3)), -- 0=cancelled, 1=waiting, 2=served, 3=skipped
    service_code TEXT NOT NULL DEFAULT 'general' REFERENCES services(code),
    service_seq INTEGER NOT NULL DEFAULT 0,
    joined_at BIGINT NOT NULL DEFAULT 0,
    served_at BIGINT NOT NULL DEFAULT 0,
    counter_id INTEGER NOT NULL DEFAULT 0,
    owner_user_id INTEGER NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_students_service_active_seq
    ON students (service_code, active, service_seq);

CREATE TABLE IF NOT EXISTS users (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name TEXT NOT NULL,
    email TEXT NOT NULL UNIQUE,
    password_hash TEXT NOT NULL, -- pbkdf2_sha256$<iter>$<saltHex>$<hashHex>
    role TEXT NOT NULL DEFAULT 'student' CHECK (role IN ('student', 'staff')),
    created_at BIGINT NOT NULL
);

CREATE TABLE IF NOT EXISTS sessions (
    token_hash TEXT PRIMARY KEY, -- SHA-256 hex of raw random session token
    user_id BIGINT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    created_at BIGINT NOT NULL,
    expires_at BIGINT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_sessions_user_id ON sessions (user_id);
CREATE INDEX IF NOT EXISTS idx_sessions_expires_at ON sessions (expires_at);

CREATE TABLE IF NOT EXISTS audit_logs (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    created_at BIGINT NOT NULL,
    actor TEXT NOT NULL,
    action TEXT NOT NULL,
    service_code TEXT NOT NULL DEFAULT '',
    token TEXT NOT NULL DEFAULT '',
    details TEXT NOT NULL DEFAULT ''
);

CREATE INDEX IF NOT EXISTS idx_audit_logs_action_id ON audit_logs (action, id DESC);

CREATE TABLE IF NOT EXISTS queue_settings (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

-- ============================================================================
-- Smart Canteen Waiting-Time Engine Tables (CANTEEN ONLY)
-- ============================================================================

CREATE TABLE IF NOT EXISTS canteen_stations (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name TEXT NOT NULL UNIQUE,
    code TEXT NOT NULL UNIQUE,
    available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1))
);

CREATE TABLE IF NOT EXISTS canteen_chefs (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name TEXT NOT NULL UNIQUE,
    station_id BIGINT NOT NULL DEFAULT 0,
    available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1))
);

CREATE INDEX IF NOT EXISTS idx_canteen_chefs_station_id ON canteen_chefs (station_id);

CREATE TABLE IF NOT EXISTS canteen_menu (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name TEXT NOT NULL UNIQUE,
    category TEXT NOT NULL,
    price DOUBLE PRECISION NOT NULL CHECK (price >= 0),
    available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1)),
    station_id BIGINT NOT NULL REFERENCES canteen_stations(id),
    individual_prep_min DOUBLE PRECISION NOT NULL CHECK (individual_prep_min > 0),
    batch_prep_min DOUBLE PRECISION NOT NULL CHECK (batch_prep_min > 0),
    max_batch_capacity INTEGER NOT NULL DEFAULT 1 CHECK (max_batch_capacity >= 1),
    extra_qty_min DOUBLE PRECISION NOT NULL DEFAULT 1.0 CHECK (extra_qty_min >= 0),
    max_batch_hold_min DOUBLE PRECISION NOT NULL DEFAULT 3.0 CHECK (max_batch_hold_min >= 0)
);

CREATE INDEX IF NOT EXISTS idx_canteen_menu_station_id ON canteen_menu (station_id);

CREATE TABLE IF NOT EXISTS canteen_orders (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    token TEXT NOT NULL UNIQUE,
    service_seq INTEGER NOT NULL,
    status TEXT NOT NULL DEFAULT 'waiting'
        CHECK (status IN ('waiting', 'preparing', 'ready', 'served', 'skipped', 'cancelled')),
    total_price DOUBLE PRECISION NOT NULL DEFAULT 0,
    placed_at BIGINT NOT NULL,
    prep_started_at BIGINT NOT NULL DEFAULT 0,
    actual_ready_at BIGINT NOT NULL DEFAULT 0,
    served_at BIGINT NOT NULL DEFAULT 0,
    predicted_prep_min DOUBLE PRECISION NOT NULL DEFAULT 0,
    predicted_food_ready_at BIGINT NOT NULL DEFAULT 0,
    batch_savings_min DOUBLE PRECISION NOT NULL DEFAULT 0,
    blocked_reason TEXT NOT NULL DEFAULT ''
);

CREATE INDEX IF NOT EXISTS idx_canteen_orders_status_seq
    ON canteen_orders (status, service_seq);

CREATE TABLE IF NOT EXISTS canteen_order_items (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    order_id BIGINT NOT NULL REFERENCES canteen_orders(id) ON DELETE CASCADE,
    menu_item_id BIGINT NOT NULL REFERENCES canteen_menu(id),
    item_name TEXT NOT NULL,
    category TEXT NOT NULL,
    unit_price DOUBLE PRECISION NOT NULL,
    quantity INTEGER NOT NULL CHECK (quantity BETWEEN 1 AND 50),
    station_id BIGINT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_canteen_order_items_order_id ON canteen_order_items (order_id);
CREATE INDEX IF NOT EXISTS idx_canteen_order_items_menu_id ON canteen_order_items (menu_item_id);

CREATE TABLE IF NOT EXISTS canteen_tasks (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    station_id BIGINT NOT NULL,
    chef_id BIGINT NOT NULL DEFAULT 0,
    menu_item_id BIGINT NOT NULL,
    item_name TEXT NOT NULL,
    tokens_csv TEXT NOT NULL,
    total_quantity INTEGER NOT NULL,
    is_batch INTEGER NOT NULL DEFAULT 0 CHECK (is_batch IN (0, 1)),
    naive_duration_min DOUBLE PRECISION NOT NULL,
    planned_duration_min DOUBLE PRECISION NOT NULL,
    batch_savings_min DOUBLE PRECISION NOT NULL DEFAULT 0,
    start_at BIGINT NOT NULL,
    end_at BIGINT NOT NULL,
    task_status TEXT NOT NULL DEFAULT 'upcoming'
        CHECK (task_status IN ('active', 'upcoming', 'blocked'))
);

CREATE INDEX IF NOT EXISTS idx_canteen_tasks_station_id ON canteen_tasks (station_id);

CREATE TABLE IF NOT EXISTS canteen_status_history (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    order_id BIGINT NOT NULL REFERENCES canteen_orders(id) ON DELETE CASCADE,
    token TEXT NOT NULL,
    from_status TEXT NOT NULL,
    to_status TEXT NOT NULL,
    changed_by TEXT NOT NULL,
    changed_at BIGINT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_canteen_status_history_order_id
    ON canteen_status_history (order_id);

CREATE TABLE IF NOT EXISTS canteen_prep_history (
    id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    order_id BIGINT NOT NULL,
    token TEXT NOT NULL,
    menu_item_id BIGINT NOT NULL,
    item_name TEXT NOT NULL,
    station_id BIGINT NOT NULL,
    quantity INTEGER NOT NULL,
    is_batch INTEGER NOT NULL DEFAULT 0 CHECK (is_batch IN (0, 1)),
    predicted_prep_min DOUBLE PRECISION NOT NULL,
    actual_prep_min DOUBLE PRECISION NOT NULL,
    error_min DOUBLE PRECISION NOT NULL,
    recorded_at BIGINT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_canteen_prep_history_order_id
    ON canteen_prep_history (order_id);

-- ============================================================================
-- Supabase Security Hardening: Lock down all tables from Data API (anon/auth)
-- ============================================================================
ALTER TABLE services               ENABLE ROW LEVEL SECURITY;
ALTER TABLE students               ENABLE ROW LEVEL SECURITY;
ALTER TABLE users                  ENABLE ROW LEVEL SECURITY;
ALTER TABLE sessions               ENABLE ROW LEVEL SECURITY;
ALTER TABLE audit_logs             ENABLE ROW LEVEL SECURITY;
ALTER TABLE queue_settings         ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_stations       ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_chefs          ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_menu           ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_orders         ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_order_items    ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_tasks          ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_status_history ENABLE ROW LEVEL SECURITY;
ALTER TABLE canteen_prep_history   ENABLE ROW LEVEL SECURITY;

REVOKE ALL ON TABLE
    services, students, users, sessions, audit_logs, queue_settings,
    canteen_stations, canteen_chefs, canteen_menu, canteen_orders,
    canteen_order_items, canteen_tasks, canteen_status_history, canteen_prep_history
FROM anon, authenticated;

-- ============================================================================
-- Idempotent Default Seed Data (Safe to re-run)
-- ============================================================================
INSERT INTO services (code, prefix, name, description, base_avg_minutes, active_counters, paused) VALUES
    ('general', 'QL', 'General Campus Queue',  'Unified queue for legacy QL tokens and quick requests.', 3, 1, 0),
    ('canteen', 'CN', 'Campus Canteen',        'Order pickup and food counter queue.',                  2, 2, 0),
    ('xerox',   'XR', 'Xerox & Printing Shop', 'Document printing, binding, and photocopy desk.',       4, 1, 0),
    ('admin',   'AD', 'Admin Office',          'Certificates, ID cards, and student inquiries.',        5, 1, 0),
    ('library', 'LB', 'Library Desk',          'Book issue, return, and clearance counter.',            2, 1, 0)
ON CONFLICT (code) DO NOTHING;

INSERT INTO canteen_stations (name, code, available) VALUES
    ('Snacks', 'SNK', 1),
    ('Noodles', 'NDL', 1),
    ('Rice & Biryani', 'RCE', 1),
    ('Beverages', 'BEV', 1)
ON CONFLICT (code) DO NOTHING;

INSERT INTO canteen_chefs (name, station_id, available)
SELECT v.name, s.id, 1
FROM (VALUES
    ('Chef Ravi',  'SNK'),
    ('Chef Meera', 'NDL'),
    ('Chef Arjun', 'RCE'),
    ('Chef Priya', 'BEV')
) AS v(name, code)
JOIN canteen_stations s ON s.code = v.code
ON CONFLICT (name) DO NOTHING;

INSERT INTO canteen_menu (name, category, price, available, station_id, individual_prep_min, batch_prep_min, max_batch_capacity, extra_qty_min, max_batch_hold_min)
SELECT v.name, v.category, v.price, 1, s.id, v.indiv, v.batch, v.cap, v.extra, v.hold
FROM (VALUES
    ('Egg Puff',        'Snacks',         25.0,  'SNK',  2.0,  4.0, 5, 0.50, 2.0),
    ('Samosa (2 pcs)',  'Snacks',         20.0,  'SNK',  2.0,  4.0, 6, 0.40, 2.0),
    ('Veg Sandwich',    'Snacks',         45.0,  'SNK',  4.0,  7.0, 3, 1.50, 2.5),
    ('Veg Noodles',     'Noodles',        70.0,  'NDL',  7.0, 10.0, 3, 1.50, 3.0),
    ('Chicken Noodles', 'Noodles',        90.0,  'NDL',  8.0, 11.5, 3, 1.75, 3.0),
    ('Veg Biryani',     'Rice & Biryani', 110.0, 'RCE', 12.0, 16.0, 4, 1.50, 4.0),
    ('Chicken Biryani', 'Rice & Biryani', 140.0, 'RCE', 12.0, 16.5, 4, 1.50, 4.0),
    ('Masala Chai',     'Beverages',      15.0,  'BEV',  2.0,  3.5, 6, 0.30, 2.0),
    ('Cold Coffee',     'Beverages',      50.0,  'BEV',  3.0,  5.0, 4, 0.70, 2.0)
) AS v(name, category, price, code, indiv, batch, cap, extra, hold)
JOIN canteen_stations s ON s.code = v.code
ON CONFLICT (name) DO NOTHING;
