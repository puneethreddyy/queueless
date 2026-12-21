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
