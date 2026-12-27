import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { DatabaseSync } from 'node:sqlite';
import { startNativeReader } from '../reader-process.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const databasePath = process.env.IPC_DB ?? path.join(ROOT, 'data', 'events.sqlite');
fs.mkdirSync(path.dirname(databasePath), { recursive: true });
const db = new DatabaseSync(databasePath);
db.exec('PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; CREATE TABLE IF NOT EXISTS events (id INTEGER PRIMARY KEY, received_at INTEGER NOT NULL, payload TEXT NOT NULL)');
const insert = db.prepare('INSERT INTO events(received_at, payload) VALUES (?, ?)');
const pending = [];
let closed = false;

function flush() {
  if (pending.length === 0 || closed) return;
  const batch = pending.splice(0, pending.length);
  db.exec('BEGIN');
  try {
    for (const payload of batch) insert.run(Date.now(), payload);
    db.exec('COMMIT');
  } catch (error) {
    db.exec('ROLLBACK');
    console.error(`[reader-db] batch failed: ${error.message}`);
  }
}

const child = startNativeReader('db', payload => {
  pending.push(payload.toString('utf8'));
  if (pending.length >= 64) flush();
});
const flushTimer = setInterval(flush, 25);
flushTimer.unref();
function stop() {
  if (closed) return;
  closed = true;
  clearInterval(flushTimer);
  const batch = pending.splice(0, pending.length);
  if (batch.length) {
    db.exec('BEGIN');
    try {
      for (const payload of batch) insert.run(Date.now(), payload);
      db.exec('COMMIT');
    } catch (error) {
      db.exec('ROLLBACK');
      console.error(`[reader-db] final batch failed: ${error.message}`);
    }
  }
  child.kill('SIGTERM');
  db.close();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
