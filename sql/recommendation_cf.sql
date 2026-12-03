CREATE TABLE IF NOT EXISTS item_similarity (
  video_id BIGINT UNSIGNED NOT NULL,
  neighbor_video_id BIGINT UNSIGNED NOT NULL,
  similarity DOUBLE NOT NULL,
  common_count BIGINT UNSIGNED NOT NULL,
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (video_id, neighbor_video_id),
  FOREIGN KEY (video_id) REFERENCES videos(id) ON DELETE CASCADE,
  FOREIGN KEY (neighbor_video_id) REFERENCES videos(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS user_similarity (
  user_id BIGINT UNSIGNED NOT NULL,
  neighbor_user_id BIGINT UNSIGNED NOT NULL,
  similarity DOUBLE NOT NULL,
  common_count BIGINT UNSIGNED NOT NULL,
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (user_id, neighbor_user_id),
  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,
  FOREIGN KEY (neighbor_user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB;
