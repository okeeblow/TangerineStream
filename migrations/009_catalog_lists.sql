-- Older pages are still usable while the first complete list is being assembled.
CREATE TABLE catalog_lists (
    server INTEGER NOT NULL REFERENCES servers(id),
    parent_kind INTEGER NOT NULL,
    parent_id TEXT NOT NULL,
    checked_at_ms INTEGER NOT NULL,
    scan TEXT NOT NULL,
    PRIMARY KEY (server, parent_kind, parent_id)
) WITHOUT ROWID;
CREATE TABLE catalog_album_versions (
    server INTEGER NOT NULL REFERENCES servers(id),
    id TEXT NOT NULL,
    imported TEXT NOT NULL,
    PRIMARY KEY (server, id)
) WITHOUT ROWID;
CREATE INDEX catalog_list_order ON catalog(server, parent_kind, parent_id, title COLLATE NOCASE, id);
