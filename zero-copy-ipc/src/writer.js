import { spawn } from 'node:child_process';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const binary = path.join(ROOT, 'native', 'build', 'ipc-writer');
const socketPath = process.env.IPC_SOCKET ?? '/tmp/zero-copy-ipc.sock';
const writer = spawn(binary, ['--socket', socketPath], {
  stdio: ['pipe', 'ignore', 'inherit'],
  env: process.env
});

writer.once('error', error => {
  console.error(`[ipc-writer] ${error.message}`);
  process.exitCode = 1;
});
process.stdin.pipe(writer.stdin);

function stop(signal) {
  if (!writer.killed) writer.kill(signal);
}
process.once('SIGINT', () => stop('SIGINT'));
process.once('SIGTERM', () => stop('SIGTERM'));
writer.once('exit', code => { process.exitCode = code ?? 1; });
