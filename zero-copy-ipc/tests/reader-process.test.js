import test from 'node:test';
import assert from 'node:assert/strict';
import { FrameDecoder } from '../src/reader-process.js';

test('decodes native reader frames split across arbitrary pipe chunks', () => {
  const received = [];
  const decoder = new FrameDecoder(frame => received.push(frame.toString()));
  const one = Buffer.from('alpha');
  const two = Buffer.from('bravo');
  const frame = value => {
    const prefix = Buffer.alloc(4);
    prefix.writeUInt32BE(value.length);
    return Buffer.concat([prefix, value]);
  };
  const all = Buffer.concat([frame(one), frame(two)]);
  decoder.push(all.subarray(0, 3));
  decoder.push(all.subarray(3, 10));
  decoder.push(all.subarray(10));
  assert.deepEqual(received, ['alpha', 'bravo']);
});

test('rejects invalid frame lengths', () => {
  const decoder = new FrameDecoder(() => {});
  const prefix = Buffer.alloc(4);
  prefix.writeUInt32BE(9000);
  assert.throws(() => decoder.push(prefix), /oversized frame/);
});
