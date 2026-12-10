const assert = require('node:assert/strict');
const { test } = require('node:test');
const { BinaryWriter } = require('google-protobuf');
const { CaptureRequest, OpenCapture, CloseCapture } = require('../generated/capture_control_pb.js');
const { startSpeechCapture } = require(process.env.MEILI_SPEECH_ADDON);

function openRequest(device = 'null', capacity = 4) {
  const open = new OpenCapture();
  open.setDevice(device);
  open.setCapacityFrames(capacity);
  const request = new CaptureRequest();
  request.setOpen(open);
  return request.serializeBinary();
}

function closeRequest() {
  const request = new CaptureRequest();
  request.setClose(new CloseCapture());
  return request.serializeBinary();
}

// Field 31 is unknown to both generated versions of CaptureRequest. With a
// payload around 4 KiB, its tag and length occupy two bytes each.
function paddedRequest(request, size) {
  const writer = new BinaryWriter();
  writer.writeBytes(31, new Uint8Array(size - request.length - 4));
  const encoded = Buffer.concat([request, writer.getResultBuffer()]);
  assert.equal(encoded.length, size);
  return encoded;
}

function offsetView(bytes, asBuffer) {
  const storage = asBuffer ? Buffer.alloc(bytes.length + 20) : new Uint8Array(bytes.length + 20);
  storage.fill(0xff);
  const view = storage.subarray(9, 9 + bytes.length);
  view.set(bytes);
  return view;
}

const invalid = { name: 'TypeError', code: 'invalid_config' };
const start = request => startSpeechCapture(request, () => {});

test('native capture rejects malformed protobuf, a missing operation, and a close used for open', () => {
  const valid = openRequest();
  for (const request of [valid.subarray(0, valid.length - 1), new CaptureRequest().serializeBinary(),
                         closeRequest(), paddedRequest(valid, 4097)]) {
    assert.throws(() => start(request), invalid);
  }
});

test('native capture validates the device name and bounds the number of outstanding frames', () => {
  for (const request of [openRequest(''), openRequest('null\0tail'), openRequest('null', 0),
                         openRequest('null', 1025), openRequest('null', 0xffffffff)]) {
    assert.throws(() => start(request), invalid);
  }
});

test('native capture requires a Uint8Array backed by an attached, non-shared ArrayBuffer', () => {
  const request = openRequest();
  const shared = new Uint8Array(new SharedArrayBuffer(request.length));
  shared.set(request);
  const detached = request.slice();
  structuredClone(detached.buffer, { transfer: [detached.buffer] });
  for (const bytes of [undefined, null, [], request.buffer, new DataView(request.buffer),
                       new Uint8ClampedArray(request), new Int16Array(request), shared, detached]) {
    assert.throws(() => start(bytes), invalid);
  }
});

test('native capture reads just the selected view and accepts unknown fields up to 4096 bytes', async () => {
  for (const capacity of [1, 1024]) {
    const handle = start(offsetView(paddedRequest(openRequest('null', capacity), 4096), false));
    await handle.close(offsetView(paddedRequest(closeRequest(), 4096), true));
  }
});

test('native close validates each protobuf before allowing the handle to stop', async () => {
  const open = openRequest();
  const close = closeRequest();
  const handle = start(offsetView(open, true));
  try {
    for (const request of [open, new CaptureRequest().serializeBinary(), close.subarray(0, 1),
                           new Uint8Array(new SharedArrayBuffer(2)), paddedRequest(close, 4097)]) {
      assert.throws(() => handle.close(request), invalid);
    }
  } finally {
    await handle.close(offsetView(close, false));
  }
});
