CREATE TABLE server_libraries (
    server INTEGER NOT NULL REFERENCES servers(id),
    library_id TEXT NOT NULL,
    name TEXT NOT NULL,
    indexed INTEGER NOT NULL DEFAULT 0,
    lost_at_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (server, library_id)
) WITHOUT ROWID;
CREATE TABLE library_albums (
    server INTEGER NOT NULL,
    album_id TEXT NOT NULL,
    library_id TEXT NOT NULL,
    PRIMARY KEY (server, album_id),
    FOREIGN KEY (server, library_id) REFERENCES server_libraries ON DELETE CASCADE
) WITHOUT ROWID;
CREATE INDEX albums_by_library ON library_albums(server, library_id);
ALTER TABLE servers ADD COLUMN filter_libraries INTEGER NOT NULL DEFAULT 0;

CREATE VIEW accessible_albums AS
SELECT a.server, a.album_id, a.library_id FROM library_albums a
JOIN server_libraries l USING(server, library_id) WHERE l.lost_at_ms=0;

CREATE VIEW accessible_tracks AS
SELECT t.*, a.library_id FROM numbered_tracks t JOIN servers s ON s.id=t.server
LEFT JOIN accessible_albums a USING(server,album_id)
WHERE s.filter_libraries=0 OR a.library_id IS NOT NULL;

-- Playlist markers keep track keys even after their library expires.
CREATE TABLE retired_track_keys (highest_key INTEGER PRIMARY KEY);
CREATE VIEW next_track_key AS SELECT 1 + max(
    coalesce((SELECT max(key) FROM tracks),0),
    coalesce((SELECT max(highest_key) FROM retired_track_keys),0)
) AS key;

CREATE VIEW library_album_tags AS
SELECT a.server,a.library_id,c.sort_tags
FROM catalog c JOIN accessible_albums a ON a.server=c.server AND a.album_id=c.id
WHERE c.parent_kind=0 AND c.parent_id='' AND c.kind=13;

CREATE VIEW library_artists AS
SELECT t.server,a.library_id,t.artist_id AS id,0 AS album_artist FROM tracks t JOIN accessible_albums a USING(server,album_id)
UNION ALL SELECT t.server,a.library_id,coalesce(nullif(t.album_artist_id,''),t.artist_id),1
FROM tracks t JOIN accessible_albums a USING(server,album_id)
WHERE t.album_artist_id<>'' OR t.album_artist='' OR t.album_artist=t.artist
UNION ALL SELECT a.server,a.library_id,p.value,0 FROM library_album_tags a,
    json_each(json_extract(nullif(a.sort_tags,''),'$.participantIds')) p
UNION ALL SELECT a.server,a.library_id,p.value,1 FROM library_album_tags a,
    json_each(json_extract(nullif(a.sort_tags,''),'$.albumArtistIds')) p;

-- Navidrome's directory API presents artists and albums as directories.
CREATE VIEW library_items AS
SELECT server, library_id, 13 AS kind, album_id AS id FROM accessible_albums
UNION ALL SELECT server, library_id, 12, album_id FROM accessible_albums
UNION ALL SELECT server, library_id, 11, library_id FROM server_libraries WHERE lost_at_ms=0
UNION ALL SELECT t.server, a.library_id, 15, t.remote_id FROM tracks t JOIN accessible_albums a USING(server,album_id)
UNION ALL SELECT t.server, a.library_id, 9, t.genre FROM tracks t JOIN accessible_albums a USING(server,album_id)
UNION ALL SELECT a.server, a.library_id, 9, g.value FROM library_album_tags a,
    json_each(json_extract(nullif(a.sort_tags,''),'$.genreNames')) g
UNION ALL SELECT server, library_id, 10, id FROM library_artists
UNION ALL SELECT server, library_id, 12, id FROM library_artists WHERE album_artist;
