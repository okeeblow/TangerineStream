ALTER TABLE tracks ADD COLUMN tag_names TEXT GENERATED ALWAYS AS (json_extract(nullif(sort_tags,''),'$.tagNames')) VIRTUAL;
ALTER TABLE catalog ADD COLUMN tag_names TEXT GENERATED ALWAYS AS (json_extract(nullif(sort_tags,''),'$.tagNames')) VIRTUAL;
CREATE INDEX track_tag_names ON tracks(server,tag_names) WHERE tag_names IS NOT NULL;
CREATE INDEX catalog_tag_names ON catalog(server,kind,tag_names) WHERE tag_names IS NOT NULL;
ALTER TABLE catalog_lists ADD COLUMN custom_tags_checked INTEGER NOT NULL DEFAULT 0;
