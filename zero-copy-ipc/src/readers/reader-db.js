import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { DatabaseSync } from 'node:sqlite';
import { DirectReader } from '../direct-reader.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const databasePath = process.env.IPC_DB ?? path.join(ROOT, 'data', 'events.sqlite');
fs.mkdirSync(path.dirname(databasePath), { recursive: true });
const db = new DatabaseSync(databasePath);
db.exec('PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; CREATE TABLE IF NOT EXISTS events (id INTEGER PRIMARY KEY, received_at INTEGER NOT NULL, payload TEXT NOT NULL)');
const insert = db.prepare('INSERT INTO events(received_at, payload) VALUES (?, ?)');
const reader = new DirectReader('db');
let stopping = false;

function writeBatch(batch) {
  if (batch.length === 0) return;
  db.exec('BEGIN');
  try {
    for (const payload of batch) insert.run(Date.now(), payload);
    db.exec('COMMIT');
  } catch (error) {
    db.exec('ROLLBACK');
    throw error;
  }
}

async function run() {
  const pending = [];
  try {
    console.error('[ipc-reader:db] READY (direct mmap)');
    while (!stopping) {
      const record = await reader.next();
      if (record === null) break;
      try {
        // SQLite's TEXT binding needs a JS string; the native-to-JS handoff
        // itself remains a zero-copy Buffer view over the mmap slot.
        pending.push(record.payload.toString('utf8'));
        if (pending.length >= 64) writeBatch(pending.splice(0, pending.length));
      } finally {
        reader.release(record);
      }
    }
    writeBatch(pending.splice(0, pending.length));
  } catch (error) {
    console.error(`[reader-db] ${error.stack ?? error}`);
    process.exitCode = 1;
  } finally {
    reader.close();
    db.close();
  }
}

function stop() {
  stopping = true;
  reader.close();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
await run();
