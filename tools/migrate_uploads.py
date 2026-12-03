#!/usr/bin/env python3
"""Run with sudo on the VM. Additive migration; always back up an existing database first."""
import argparse
import pathlib
import re
import subprocess

p = argparse.ArgumentParser()
p.add_argument('--database', required=True)
p.add_argument('--backup', type=pathlib.Path, required=True)
args = p.parse_args()
if not re.fullmatch(r'[a-zA-Z0-9_]+', args.database):
    raise SystemExit('Invalid database name')
db = args.database

def sql(statement):
    return subprocess.run(['mysql', '--batch', '--skip-column-names'], input=statement,
                          text=True, capture_output=True, check=True).stdout.strip()

if sql("SELECT SCHEMA_NAME FROM information_schema.SCHEMATA WHERE SCHEMA_NAME='" + db + "'"):
    args.backup.parent.mkdir(parents=True, exist_ok=True)
    with args.backup.open('xb') as out:
        subprocess.run(['mysqldump', '--single-transaction', '--routines', '--triggers',
                        '--databases', db], stdout=out, check=True)
    args.backup.chmod(0o600)

schema = (pathlib.Path(__file__).resolve().parents[1] / 'sql/schema.sql').read_text()
sql(schema.replace('shortvideo', db))
columns = {
    'chunk_size': 'BIGINT UNSIGNED NOT NULL DEFAULT 8388608',
    'expected_sha256': "CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL DEFAULT ''",
    'content_sha256': "CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL DEFAULT ''",
    'upload_mode': "ENUM('whole','chunks') NOT NULL DEFAULT 'whole'",
    'create_key': 'VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin NULL',
}
for name, definition in columns.items():
    exists = sql(f"SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA='{db}' "
                 f"AND TABLE_NAME='videos' AND COLUMN_NAME='{name}'")
    if exists == '0':
        sql(f'ALTER TABLE `{db}`.videos ADD COLUMN {name} {definition}')
for name, definition in {
    'upload_create_idx': 'UNIQUE KEY upload_create_idx(user_id,create_key)',
    'reuse_original_idx': 'INDEX reuse_original_idx(user_id,content_sha256,upload_bytes)',
    'upload_expiry_idx': 'INDEX upload_expiry_idx(upload_mode,state,updated_at)',
}.items():
    exists = sql(f"SELECT COUNT(*) FROM information_schema.STATISTICS WHERE TABLE_SCHEMA='{db}' "
                 f"AND TABLE_NAME='videos' AND INDEX_NAME='{name}'")
    if exists == '0':
        sql(f'ALTER TABLE `{db}`.videos ADD {definition}')
print('Upload schema ready:', db)
