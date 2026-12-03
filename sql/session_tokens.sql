CREATE TABLE IF NOT EXISTS session_tokens (
  session_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  access_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  refresh_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  access_expires_at DATETIME NOT NULL,
  FOREIGN KEY(session_hash) REFERENCES sessions(token_hash) ON DELETE CASCADE
) ENGINE=InnoDB;
