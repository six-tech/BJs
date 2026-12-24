import test from "node:test";
import assert from "node:assert/strict";

import {
  COLLECT_COST_RATIO,
  COLLECT_MS,
  EXCEPTION,
  HANDLE_FALSE,
  HANDLE_NULL,
  HANDLE_TRUE,
  HANDLE_UNDEFINED,
  INDEX_BITS,
  INDEX_MASK,
  MAX_GENERATION,
  OPS,
  createBjsWebHost,
  unpackPrimitives,
} from "../js/bjs_web.js";

function makeMemory(bytes = 65536) {
  return { buffer: new ArrayBuffer(bytes) };
}

test("immortal handles 0..=3 are fixed, immutable, and never freed", () => {
  const host = createBjsWebHost({ memory: makeMemory() });

  assert.equal(host.put(undefined), HANDLE_UNDEFINED);
  assert.equal(host.put(null), HANDLE_NULL);
  assert.equal(host.put(false), HANDLE_FALSE);
  assert.equal(host.put(true), HANDLE_TRUE);

  assert.equal(host.get(HANDLE_UNDEFINED), undefined);
  assert.equal(host.get(HANDLE_NULL), null);
  assert.equal(host.get(HANDLE_FALSE), false);
  assert.equal(host.get(HANDLE_TRUE), true);

  for (let id = 0; id < 4; id++) {
    assert.equal(host.imports.tinto_bjs_value_op(OPS.RETAIN, id, 0, 0, 0), id);
    host.imports.tinto_bjs_value_op(OPS.RELEASE, id, 0, 0, 0);
    assert.equal(host.slot(id).refs, Infinity);
  }
  assert.equal(host.retained, 0);
  host.dispose();
});

test("sign normalization (>>> 0) handles gen >= 2048 arriving as negative Wasm i32", () => {
  const host = createBjsWebHost({ memory: makeMemory() });

  // Cycle slot 4 up to generation 2048 where bit 31 is set (0x80000004).
  for (let gen = 0; gen < 2048; gen++) {
    const h = host.put({ gen });
    assert.equal(h & INDEX_MASK, 4);
    assert.equal(h >>> INDEX_BITS, gen);
    host.release(h);
  }

  const highHandle = host.put(42.5);
  assert.equal(highHandle, 0x80000004);
  const signedI32 = highHandle | 0;
  assert.ok(signedI32 < 0, "gen 2048 handle must be negative as signed i32");

  // Pass negative signed i32 directly through Wasm import boundary.
  assert.equal(host.imports.tinto_bjs_value_op(OPS.AS_NUMBER, signedI32, 0, 0, 0), 42.5);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.RETAIN, signedI32, 0, 0, 0), highHandle);
  assert.equal(host.slot(signedI32).refs, 2);

  // Release twice via negative signed i32: must not be mistaken for immortal (< 4).
  host.imports.tinto_bjs_value_op(OPS.RELEASE, signedI32, 0, 0, 0);
  assert.equal(host.slot(signedI32).refs, 1);
  host.imports.tinto_bjs_value_op(OPS.RELEASE, signedI32, 0, 0, 0);
  assert.equal(host.retained, 0);
  assert.throws(() => host.get(signedI32), ReferenceError);

  host.dispose();
});

test("resting slot quarantine isolates generation-wrapped slots until collect()", () => {
  const host = createBjsWebHost({ memory: makeMemory() });

  for (let gen = 0; gen <= MAX_GENERATION; gen++) {
    const h = host.put(gen);
    assert.equal(h & INDEX_MASK, 4);
    assert.equal(h >>> INDEX_BITS, gen);
    // Simulate negative i32 arrival for gen >= 2048.
    host.imports.tinto_bjs_value_op(OPS.RELEASE, h | 0, 0, 0, 0);
  }

  assert.equal(host.retained, 0);
  assert.equal(host.freeCount, 0);
  assert.equal(host.restingCount, 1);

  // Allocation before quiescent collect() must use slot 5, not resting slot 4.
  const next = host.put("fresh");
  assert.equal(next & INDEX_MASK, 5);
  assert.equal(next >>> INDEX_BITS, 0);
  assert.equal(host.restingCount, 1);

  // Quiescent collect() flushes resting slot 4 back into freeSlots with generation 0.
  host.collect();
  assert.equal(host.restingCount, 0);
  assert.equal(host.freeCount, 1);

  const reborn = host.put("reborn");
  assert.equal(reborn & INDEX_MASK, 4);
  assert.equal(reborn >>> INDEX_BITS, 0);
  assert.equal(host.get(reborn), "reborn");

  host.dispose();
});

test("WeakRef wrapper identity preserves a.x === a.x and queues finalizations", () => {
  const calls = [];
  const host = createBjsWebHost({
    memory: makeMemory(),
    onHostCall: req => {
      calls.push(req);
      return `ok:${req.name}:${req.hostId}:${req.args.join(",")}`;
    },
  });

  const classId = host.registerClass({
    name: "Widget",
    constructible: true,
    members: [{ name: "ping", kind: "method", memberId: 7, arity: 1 }],
  });

  const h1 = host.imports.tinto_bjs_value_op(OPS.WRAP_NATIVE, classId, 101, 0, 1);
  const h2 = host.imports.tinto_bjs_value_op(OPS.WRAP_NATIVE, classId, 101, 0, 1);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.SAME_VALUE, h1, h2, 0, 0), 1);
  assert.strictEqual(host.get(h1), host.get(h2));
  assert.equal(host.imports.tinto_bjs_value_op(OPS.GET_NATIVE_HOST_ID, h1, classId, 0, 0), 101);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.GET_NATIVE_HOST_ID, h1, classId + 1, 0, 0), 0);

  // Calling a native prototype method invokes onHostCall with the bound hostId.
  const reply = host.get(h1).ping("hi");
  assert.equal(reply, "ok:ping:101:hi");
  assert.equal(calls.length, 1);
  assert.equal(calls[0].memberId, 7);

  // Enqueued finalizations drain cleanly through OP_DRAIN_FINALIZED with growth retry.
  host.enqueueFinalized(classId, 101);
  host.enqueueFinalized(classId, 202);
  const mem = makeMemory(1024);
  const host2 = createBjsWebHost({ memory: mem });
  host2.enqueueFinalized(3, 500);
  host2.enqueueFinalized(4, 600);
  // Too small buffer returns negative required byte count (2 * 12 = 24).
  assert.equal(host2.imports.tinto_bjs_read_bytes(OPS.DRAIN_FINALIZED, 1, 0, 12, 0), -24);
  // Retry with full size writes 24 bytes and drains queue.
  assert.equal(host2.imports.tinto_bjs_read_bytes(OPS.DRAIN_FINALIZED, 1, 0, 24, 0), 24);
  const dv = new DataView(mem.buffer, 0, 24);
  assert.equal(dv.getUint32(0, true), 3);
  assert.equal(dv.getUint32(4, true), 500);
  assert.equal(dv.getUint32(12, true), 4);
  assert.equal(dv.getUint32(16, true), 600);
  assert.equal(host2.isFinalizing, false);

  host.dispose();
  host2.dispose();
});

test("two-pass UTF-8 string read, Uint8Array/ArrayBuffer transfer, and packed op-49 batching", () => {
  const mem = makeMemory(4096);
  const host = createBjsWebHost({ memory: mem });
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();

  // Write UTF-8 string into linear memory and construct browser string via OP_NEW_STRING.
  const sample = "hello 🌍 世界 — emoji & CJK";
  const sampleBytes = encoder.encode(sample);
  new Uint8Array(mem.buffer, 0, sampleBytes.length).set(sampleBytes);
  const strHandle = host.imports.tinto_bjs_write_bytes(OPS.NEW_STRING, 0, 0, sampleBytes.length, 0);
  assert.equal(host.get(strHandle), sample);

  // Pass 1: tiny 8-byte buffer returns negated UTF-16 length.
  const firstPass = host.imports.tinto_bjs_read_bytes(OPS.READ_UTF8, strHandle, 256, 8, 0);
  assert.equal(firstPass, -sample.length);
  // Pass 2: grow to units * 3 and decode exact UTF-8.
  const cap = sample.length * 3;
  const written = host.imports.tinto_bjs_read_bytes(OPS.READ_UTF8, strHandle, 256, cap, 0);
  assert.equal(written, sampleBytes.length);
  assert.equal(decoder.decode(new Uint8Array(mem.buffer, 256, written)), sample);

  // Uint8Array and ArrayBuffer round-trip.
  const payload = new Uint8Array([10, 20, 30, 40, 255, 0, 77]);
  new Uint8Array(mem.buffer, 512, payload.length).set(payload);
  const u8Handle = host.imports.tinto_bjs_write_bytes(OPS.NEW_UINT8_ARRAY, 0, 512, payload.length, 0);
  const abHandle = host.imports.tinto_bjs_write_bytes(OPS.NEW_ARRAY_BUFFER, 0, 512, payload.length, 0);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.BYTE_LENGTH, u8Handle, 0, 0, 0), payload.length);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.BYTE_LENGTH, abHandle, 0, 0, 0), payload.length);
  assert.equal(host.imports.tinto_bjs_read_bytes(OPS.COPY_BYTES, u8Handle, 600, payload.length, 0), payload.length);
  assert.deepEqual(new Uint8Array(mem.buffer, 600, payload.length), payload);
  assert.equal(host.imports.tinto_bjs_read_bytes(OPS.COPY_BYTES, abHandle, 700, payload.length, 0), payload.length);
  assert.deepEqual(new Uint8Array(mem.buffer, 700, payload.length), payload);

  // Packed op-49 object entries with retry caching (getter evaluated once across retry!).
  let getterRuns = 0;
  const obj = {
    ok: true,
    num: 2.5,
    get label() {
      getterRuns++;
      return "hello-café";
    },
    when: new Date(1_700_000_000_000),
    nested: { ignored: 1 },
  };
  const objHandle = host.put(obj);
  // First attempt with 8-byte buffer returns -needed and caches scratch.
  const neededNeg = host.imports.tinto_bjs_read_bytes(OPS.PACK_PRIMITIVES, objHandle, 1024, 8, 1);
  assert.ok(neededNeg < 0);
  assert.equal(getterRuns, 1);
  const needed = -neededNeg;
  // Retry copies cached bytes without re-evaluating getter.
  const copied = host.imports.tinto_bjs_read_bytes(OPS.PACK_PRIMITIVES, objHandle, 1024, needed, 1);
  assert.equal(copied, needed);
  assert.equal(getterRuns, 1);

  const unpacked = unpackPrimitives(new Uint8Array(mem.buffer, 1024, copied), true);
  assert.deepEqual(unpacked, [
    { key: "ok", value: { kind: "bool", value: true } },
    { key: "num", value: { kind: "number", value: 2.5 } },
    { key: "label", value: { kind: "string", value: "hello-café" } },
    { key: "when", value: { kind: "date", value: 1_700_000_000_000 } },
    { key: "nested", value: { kind: "other" } },
  ]);

  // Packed op-49 on non-array with entries=0 returns NaN.
  assert.ok(Number.isNaN(host.imports.tinto_bjs_read_bytes(OPS.PACK_PRIMITIVES, objHandle, 1024, 256, 0)));

  host.dispose();
});

test("throttled trace()/collect() weakens cycle-accounted slots and promotes on retain/instance access", () => {
  let fakeTime = 1000;
  const scheduled = [];
  const host = createBjsWebHost({
    memory: makeMemory(),
    now: () => fakeTime,
    scheduleTimer: (fn, ms) => {
      scheduled.push({ fn, ms });
      return scheduled.length;
    },
    cancelTimer: () => {},
  });

  const classId = host.registerClass({ name: "Owner" });
  const peerObj = host.wrapNativeObject(classId, 42);
  const callbackObj = { tag: "cb" };
  const cbHandle = host.put(callbackObj);

  // Account for all references (refs === 1 === edgeCount) via setGcRefs.
  host.setGcRefs(42, [cbHandle]);
  host.collect();

  // Slot must now be weakened to WeakRef and mirrored on peerObj.
  const slotAfterCollect = host.slot(cbHandle);
  assert.ok(slotAfterCollect.weak instanceof WeakRef);
  assert.equal(slotAfterCollect.value, undefined);
  assert.strictEqual(host.get(cbHandle), callbackObj);

  // Calling OP_GET_NATIVE_HOST_ID on peerObj promotes its escapable weak callback slots back to strong.
  const peerHandle = host.put(peerObj);
  assert.equal(host.imports.tinto_bjs_value_op(OPS.GET_NATIVE_HOST_ID, peerHandle, classId, 0, 0), 42);
  assert.equal(slotAfterCollect.weak, undefined);
  assert.strictEqual(slotAfterCollect.value, callbackObj);

  // Collect again -> weakens again; retain() must promote back to strong.
  host.collect();
  assert.ok(host.slot(cbHandle).weak instanceof WeakRef);
  host.retain(cbHandle);
  assert.equal(host.slot(cbHandle).weak, undefined);
  assert.strictEqual(host.slot(cbHandle).value, callbackObj);

  // Now refs === 2 while edgeCount === 1 -> collect() MUST keep slot strong.
  host.collect();
  assert.equal(host.slot(cbHandle).weak, undefined);
  assert.strictEqual(host.slot(cbHandle).value, callbackObj);

  // Verify collectDelay enforces at least COLLECT_MS and COLLECT_COST_RATIO * lastCollectCost.
  assert.equal(host.collectDelay(fakeTime), Math.max(COLLECT_MS, COLLECT_COST_RATIO * host.lastCollectCost));
  fakeTime += COLLECT_MS + 10;
  assert.equal(host.collectDelay(fakeTime), 0);

  // Verify schedule() queues a throttled timer when dirty.
  host.release(cbHandle);
  host.boundary(() => {});
  assert.ok(scheduled.length >= 1);

  host.dispose();
});

test("error capture preserves fallback and returns EXCEPTION sentinel without leaking", () => {
  const mem = makeMemory(1024);
  const host = createBjsWebHost({ memory: mem });

  // Reading a stale handle returns EXCEPTION and captures ReferenceError message.
  const staleRes = host.imports.tinto_bjs_value_op(OPS.TYPE_TAG, 999, 0, 0, 0);
  assert.equal(staleRes, EXCEPTION);
  const msgHandle = host.imports.tinto_bjs_value_op(OPS.TAKE_ERROR_MSG, 0, 0, 0, 0);
  assert.ok(msgHandle !== EXCEPTION);
  assert.match(host.get(msgHandle), /released or stale/i);
  host.release(msgHandle);

  host.dispose();
});
