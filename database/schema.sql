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
    counter_id INTEGER NOT NULL DEFAULT 0
);

-- Legacy settings table kept in sync for backward compatibility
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
