-- Use the same release identity as the album browser when the server omits its ID.
ALTER TABLE tracks ADD COLUMN numbering_album TEXT GENERATED ALWAYS AS
    (CASE WHEN album_id<>'' THEN album_id WHEN album<>'' THEN char(31)||album||char(31)||coalesce(nullif(album_artist,''),artist) ELSE '' END) VIRTUAL;
CREATE INDEX tracks_album_numbers ON tracks(server,numbering_album,track_number);
CREATE INDEX tracks_first_101 ON tracks(server,numbering_album) WHERE track_number=101;

CREATE TABLE albums_starting_at_101 (
    server INTEGER NOT NULL REFERENCES servers(id),
    numbering_album TEXT NOT NULL,
    PRIMARY KEY(server,numbering_album)
) WITHOUT ROWID;

-- Only check releases with a possible first track. Indexed membership excludes
-- removed songs that are still in the audio cache.
-- Before indexing finishes, an album's known track count can establish completeness.
CREATE VIEW complete_albums_starting_at_101 AS
SELECT t.server,t.numbering_album
FROM (SELECT DISTINCT server,numbering_album FROM tracks WHERE track_number=101 AND numbering_album<>'') a
JOIN tracks t USING(server,numbering_album)
LEFT JOIN catalog_lists l ON l.server=t.server AND l.parent_kind=7 AND l.parent_id=''
LEFT JOIN catalog c ON c.server=t.server AND c.parent_kind=7 AND c.parent_id='' AND c.kind=15 AND c.id=t.remote_id AND c.slot=0
LEFT JOIN catalog member ON member.server=t.server AND member.parent_kind=13 AND member.parent_id=t.numbering_album
                         AND member.kind=15 AND member.id=t.remote_id AND member.slot=0
LEFT JOIN catalog_totals album ON album.server=t.server AND album.kind=13 AND album.id=t.numbering_album
WHERE CASE WHEN l.server IS NOT NULL THEN c.track_key=t.key
           WHEN EXISTS (SELECT 1 FROM catalog listed WHERE listed.server=t.server AND listed.parent_kind=13
                        AND listed.parent_id=t.numbering_album AND listed.kind=15) THEN member.track_key=t.key
           ELSE 1 END
GROUP BY t.server,t.numbering_album
HAVING min(nullif(t.track_number,0))=101
   AND max(t.track_number=101 AND (t.disc_number IN (0,1) OR json_extract(nullif(t.sort_tags,''),'$.folderDisc')='1')
           AND json_extract(nullif(t.sort_tags,''),'$.combinedTrack') IS NULL
           AND json_extract(nullif(t.sort_tags,''),'$.vinylPosition') IS NULL)
   AND (max(l.server) IS NOT NULL OR count(*)=max(album.songs) OR EXISTS
        (SELECT 1 FROM catalog_lists release WHERE release.server=t.server AND release.parent_kind=13
         AND release.parent_id=t.numbering_album));

CREATE VIEW numbered_tracks AS
SELECT t.*, (a.server IS NOT NULL AND track_number BETWEEN 101 AND 999 AND track_number%100<>0
             AND (disc_number IN (0,track_number/100) OR json_extract(nullif(sort_tags,''),'$.folderDisc')='1')
             AND json_extract(nullif(sort_tags,''),'$.combinedTrack') IS NULL
             AND json_extract(nullif(sort_tags,''),'$.vinylPosition') IS NULL) AS disc_in_track
FROM tracks t LEFT JOIN albums_starting_at_101 a USING(server,numbering_album);
