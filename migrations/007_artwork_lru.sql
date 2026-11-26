CREATE INDEX artwork_lru ON artwork(last_used_at_ms, server DESC, cover_key DESC);
