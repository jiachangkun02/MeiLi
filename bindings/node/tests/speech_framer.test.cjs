const assert = require('node:assert/strict');
const { test } = require('node:test');
const { SpeechFramer } = require(process.env.MEILI_SPEECH_ADDON);

test('accepts the selected view and returns independent, JS-owned frame storage', () => {
  const framer = new SpeechFramer();
  const reference = new SpeechFramer();
  const frames = [];
  const expected = [];
  // The 300-sample tail adds exactly 100 samples to the 16 kHz output.
  for (let block = 0; block < 11; ++block) {
    const length = block < 10 ? 960 : 300;
    const storage = new Int16Array(length + 16).fill(-30000);
    const view = storage.subarray(8, length + 8);
    for (let i = 0; i < length; ++i) {
      view[i] = Math.round(12000 * Math.sin(2 * Math.PI * 400 * (block * 960 + i) / 48000));
    }
    expected.push(...reference.push(view.slice()));
    frames.push(...framer.push(view));
    storage.fill(32767);
  }
  assert.ok(frames.length > 0, 'full frames must arrive during streaming');
  frames.push(...framer.flush());
  expected.push(...reference.flush());
  assert.deepEqual(frames, expected);
  assert.deepEqual(frames.map(frame => frame.length), [...Array(10).fill(320), 100]);
  assert.ok(frames.every(frame => frame instanceof Int16Array));
  assert.equal(new Set(frames.map(frame => frame.buffer)).size, frames.length);
  assert.ok(frames[1].some(value => Math.abs(value) > 10000));
  frames[0].fill(0);
  assert.deepEqual(frames[1], expected[1]);
});

test('propagates native capacity and terminal errors with stable codes', () => {
  const framer = new SpeechFramer();
  assert.deepEqual(framer.push(new Int16Array()), []);
  assert.throws(() => framer.push(new Int16Array(961)), { code: 'capacity_exceeded' });
  framer.push(new Int16Array(300));
  assert.deepEqual(framer.flush().map(frame => frame.length), [100]);
  assert.deepEqual(framer.flush(), []);
  assert.throws(() => framer.push(new Int16Array(3)), { code: 'invalid_state' });
});

test('invalid JavaScript arguments and detached or shared buffers leave the framer usable', () => {
  assert.throws(() => SpeechFramer(), TypeError);
  assert.throws(() => new SpeechFramer(1), TypeError);
  const framer = new SpeechFramer();
  const detached = new Int16Array(3);
  structuredClone(detached.buffer, { transfer: [detached.buffer] });
  for (const bad of [undefined, null, [], new Uint16Array(3), Buffer.alloc(6),
                     new Int16Array(new SharedArrayBuffer(6)), detached]) {
    assert.throws(() => framer.push(bad), { name: 'TypeError', code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => framer.push(), TypeError);
  assert.throws(() => framer.push(new Int16Array(), 0), TypeError);
  assert.throws(() => framer.flush(1), TypeError);
  assert.throws(() => SpeechFramer.prototype.flush.call({}), TypeError);
  framer.push(new Int16Array(6));
  assert.deepEqual(framer.flush().map(frame => frame.length), [2]);
});

test('PlaybackFramer preserves 48 kHz samples and exposes a separately owned short tail', () => {
  const { PlaybackFramer } = require(process.env.MEILI_SPEECH_ADDON);
  const framer = new PlaybackFramer(48000);
  const data = Int16Array.from({length: 965}, (_, i) => i - 480);
  const view = data.subarray(1, 963);
  const expected = view.slice();
  const [full] = framer.push(view);
  data.fill(0);
  const [tail] = framer.flush();
  assert.deepEqual(full, expected.slice(0, 960));
  assert.deepEqual(tail, expected.slice(960));
  assert.notEqual(full.buffer, tail.buffer);
  assert.deepEqual(framer.flush(), []);
});

test('PlaybackFramer accepts only integer rates in the supported interval', () => {
  const { PlaybackFramer } = require(process.env.MEILI_SPEECH_ADDON);
  for (const bad of [NaN, Infinity, 7999, 192001, 24000.5, 2 ** 32 + 24000]) {
    assert.throws(() => new PlaybackFramer(bad), { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });
  }
  for (const bad of ['24000', undefined, 24000n, null]) {
    assert.throws(() => new PlaybackFramer(bad), { name: 'TypeError', code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const rate of [8000, 22050, 192000]) {
    const framer = new PlaybackFramer(rate);
    assert.deepEqual(framer.flush(), []);
  }
});
