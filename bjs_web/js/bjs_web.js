// Zero-dependency browser JS bridge companion for `bjs_web` (`wasm32-unknown-unknown`).
// Shares packed 20-bit-index / 12-bit-generation handles, immortal sentinels (0..=3),
// resting-slot quarantine, WeakRef/FinalizationRegistry wrapper identity, two-pass
// linear-memory string/binary/op-49 transfers, and throttled cross-boundary cycle
// accounting with `bjs_web/src/{handles,ffi,layer}.blood`.

export const INDEX_BITS = 20;
export const INDEX_MASK = (1 << INDEX_BITS) - 1;
export const MAX_GENERATION = (1 << (32 - INDEX_BITS)) - 1;
export const EXCEPTION = 0xffffffff;

export const HANDLE_UNDEFINED = 0;
export const HANDLE_NULL = 1;
export const HANDLE_FALSE = 2;
export const HANDLE_TRUE = 3;
export const HANDLE_FIRST_DYNAMIC = 4;

export const COLLECT_MS = 100;
export const COLLECT_COST_RATIO = 20;
const NUMBER_KEY_GENERATIONS = 2 ** 21;

export const OPS = Object.freeze({
  TYPE_TAG: 0,
  AS_BOOL: 1,
  AS_NUMBER: 2,
  STR_UTF16_LEN: 3,
  READ_UTF8: 4,
  BYTE_LENGTH: 5,
  COPY_BYTES: 6,
  GET_PROP: 9,
  RETAIN: 16,
  RELEASE: 17,
  NEW_NUMBER: 18,
  NEW_STRING: 19,
  NEW_UINT8_ARRAY: 20,
  NEW_ARRAY_BUFFER: 22,
  SET_PROP: 24,
  CALL_FN: 26,
  WRAP_NATIVE: 28,
  GET_NATIVE_HOST_ID: 29,
  SAME_VALUE: 32,
  TAKE_ERROR_MSG: 38,
  TRACE_EDGE: 46,
  PACK_PRIMITIVES: 49,
  VM_CREATE: 60,
  VM_DESTROY: 61,
  VM_STOP: 62,
  VM_IS_OOM: 63,
  VM_IS_FINALIZING: 64,
  VM_RUN_GC: 65,
  VM_DRAIN_MICROTASKS: 66,
  VM_DRAIN_REJECTIONS: 67,
  REGISTER_CLASS: 68,
  SET_GC_REFS: 69,
  DRAIN_FINALIZED: 70,
  EVAL_SCRIPT: 71,
  EVAL_MODULE: 72,
  SUBMIT_PACKED_OPS: 73,
  INVALIDATE_MODULE: 74,
  LOAD_CHUNK: 75,
});

// Capture runtime timers before any app/test code replaces globals.
const defaultSetTimeout = globalThis.setTimeout.bind(globalThis);
const defaultClearTimeout = globalThis.clearTimeout.bind(globalThis);
const defaultNow = () => globalThis.performance.now();

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

/**
 * Unpacks an op-49 primitive buffer (`entries = false` for arrays, `true` for objects).
 */
export function unpackPrimitives(bytes, entries = false) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let at = 0;
  const take = len => {
    if (len < 0 || at + len > bytes.byteLength) {
      throw new RangeError("packed primitive buffer truncated");
    }
    const start = at;
    at += len;
    return start;
  };
  const readU32 = () => {
    const start = take(4);
    return view.getUint32(start, true);
  };
  const readF64 = () => {
    const start = take(8);
    return view.getFloat64(start, true);
  };
  const readStr = len => {
    const start = take(len);
    return textDecoder.decode(bytes.subarray(start, start + len));
  };

  const count = readU32();
  const out = [];
  for (let i = 0; i < count; i++) {
    const key = entries ? readStr(readU32()) : "";
    const tag = bytes[take(1)];
    let value;
    switch (tag) {
      case 1:
        value = { kind: "bool", value: false };
        break;
      case 2:
        value = { kind: "bool", value: true };
        break;
      case 3:
        value = { kind: "number", value: readF64() };
        break;
      case 4:
        value = { kind: "string", value: readStr(readU32()) };
        break;
      case 5:
        value = { kind: "date", value: readF64() };
        break;
      default:
        value = { kind: "other" };
        break;
    }
    out.push({ key, value });
  }
  return out;
}

/**
 * Creates a browser-native JS host bridge instance matching `bjs_web` Wasm imports.
 */
export function createBjsWebHost(options = {}) {
  const memorySource = typeof options.memory === "function"
    ? options.memory
    : () => options.memory;
  const onHostCall = options.onHostCall ?? null;
  const now = options.now ?? defaultNow;
  const scheduleTimer = options.scheduleTimer ?? defaultSetTimeout;
  const cancelTimer = options.cancelTimer ?? defaultClearTimeout;

  // Handle table slots: indices 0..=3 are immortal primitives.
  const slots = [undefined, null, false, true].map(value => ({
    value,
    refs: Infinity,
    generation: 0,
    weak: undefined,
    fresh: false,
    object: false,
  }));
  const freeSlots = [];
  const resting = [];

  // Native wrapper classes, WeakRef identity cache, FinalizationRegistry, and GC edges.
  const classes = new Map();
  const wrapperByHostId = new Map(); // hostId -> WeakRef<object>
  const wrapperMeta = new WeakMap(); // object -> { classId, hostId }
  const classPeers = new Map(); // hostId -> WeakRef<object>
  const nodes = new Map(); // nodeId -> WeakRef<object>
  const accessors = new Map(); // accessorKey -> WeakRef<object>
  const gcRefs = new Map(); // hostId -> number[] (handle IDs)
  const finalizedQueue = [];
  const rejectionQueue = [];
  const moduleCache = new Map();

  let nextVmId = 1;
  let nextClassId = 1;
  let closed = false;
  let stopped = false;
  let oom = false;
  let finalizing = false;
  let error = null;
  let hasError = false;

  // Cross-boundary cycle-accounting state.
  let depth = 0;
  let dirty = false;
  let pendingStrong = 0;
  let mirrors = new WeakMap();
  let escapable = new Map();
  let activeEdges = null;
  let traceHook = options.trace ?? null;
  let collectTimer = 0;
  let lastCollect = 0;
  let lastCollectCost = 0;

  // Op-49 packed primitive scratch & retry cache.
  let scratch = new Uint8Array(1024);
  let scratchView = new DataView(scratch.buffer);
  let packedHandle = -1;
  let packedMode = 0;
  let packedLength = 0;
  let packing = false;

  // Dynamic read-buffer retry caches (finalized & rejections).
  let pendingFinalizedBytes = null;
  let pendingRejectionBytes = null;

  const finalizers = new FinalizationRegistry(meta => {
    if (closed) return;
    // Ignore stale wrappers if wrapNativeObject already replaced the live wrapper.
    if (wrapperByHostId.get(meta.hostId)?.deref()) return;
    wrapperByHostId.delete(meta.hostId);
    classPeers.delete(meta.hostId);
    gcRefs.delete(meta.hostId);
    finalizedQueue.push({ classId: meta.classId, hostId: meta.hostId });
  });

  function getMemoryBuffer() {
    const mem = memorySource();
    if (!mem || !mem.buffer) {
      throw new Error("bjs_web host requires a WebAssembly.Memory or { buffer }");
    }
    return mem.buffer;
  }

  function memBytes(ptr, len) {
    return new Uint8Array(getMemoryBuffer(), ptr >>> 0, len >>> 0);
  }

  function readUtf8FromMemory(ptr, len) {
    return textDecoder.decode(memBytes(ptr, len));
  }

  function ensureScratch(needed) {
    if (scratch.length >= needed) return;
    const next = new Uint8Array(Math.max(needed, scratch.length * 2));
    next.set(scratch);
    scratch = next;
    scratchView = new DataView(next.buffer);
  }

  function packPrimitivesIntoScratch(value, entries) {
    let at = 4;
    let count = 0;
    const writeStr = str => {
      const n = str.length;
      ensureScratch(at + 4 + n * 3);
      let i = 0;
      for (; i < n; i++) {
        const code = str.charCodeAt(i);
        if (code > 0x7f) break;
        scratch[at + 4 + i] = code;
      }
      const written = i === n
        ? n
        : i + textEncoder.encodeInto(str.slice(i), scratch.subarray(at + 4 + i)).written;
      scratchView.setUint32(at, written, true);
      at += 4 + written;
    };
    const writeItem = item => {
      ensureScratch(at + 9);
      if (typeof item === "boolean") {
        scratch[at++] = item ? 2 : 1;
      } else if (typeof item === "number") {
        scratch[at] = 3;
        scratchView.setFloat64(at + 1, item, true);
        at += 9;
      } else if (typeof item === "string") {
        scratch[at++] = 4;
        writeStr(item);
      } else if (
        item !== null &&
        typeof item === "object" &&
        Object.prototype.toString.call(item) === "[object Date]"
      ) {
        scratch[at] = 5;
        scratchView.setFloat64(at + 1, Date.prototype.getTime.call(item), true);
        at += 9;
      } else {
        scratch[at++] = 0;
      }
      count++;
    };

    if (!entries) {
      for (let i = 0; i < value.length; i++) writeItem(value[i]);
    } else if (value !== null && (typeof value === "object" || typeof value === "function")) {
      for (const key of Object.keys(value)) {
        writeStr(key);
        writeItem(value[key]);
      }
    }
    scratchView.setUint32(0, count, true);
    return at;
  }

  function accessorKey(owner, generation) {
    return generation < NUMBER_KEY_GENERATIONS
      ? generation * 0x100000000 + owner
      : `${owner}:${generation}`;
  }

  function put(value) {
    if (closed) throw new Error("bjs_web host was disposed");
    if (value === undefined) return HANDLE_UNDEFINED;
    if (value === null) return HANDLE_NULL;
    if (value === false) return HANDLE_FALSE;
    if (value === true) return HANDLE_TRUE;
    const index = freeSlots.length > 0 ? freeSlots.pop() : slots.length;
    if (index >= INDEX_MASK) {
      throw new RangeError("too many retained browser values");
    }
    const generation = slots[index]?.generation ?? 0;
    const isObject = (typeof value === "object" && value !== null) || typeof value === "function";
    if (isObject) pendingStrong++;
    slots[index] = {
      value,
      refs: 1,
      generation,
      weak: undefined,
      fresh: true,
      object: isObject,
    };
    return ((generation << INDEX_BITS) | index) >>> 0;
  }

  function slot(id) {
    if (closed) throw new Error("bjs_web host was disposed");
    id >>>= 0;
    const entry = slots[id & INDEX_MASK];
    if (!entry || entry.refs === 0 || entry.generation !== (id >>> INDEX_BITS)) {
      throw new ReferenceError("browser value handle was released or stale");
    }
    return entry;
  }

  function get(id) {
    const entry = slot(id);
    const val = entry.weak ? entry.weak.deref() : entry.value;
    if (entry.weak && val === undefined) {
      throw new ReferenceError("browser value was garbage collected");
    }
    return val;
  }

  function retain(id) {
    id >>>= 0;
    if (id < HANDLE_FIRST_DYNAMIC) return id;
    const entry = slot(id);
    entry.refs++;
    if (entry.weak) {
      const val = entry.weak.deref();
      if (val !== undefined) entry.value = val;
      entry.weak = undefined;
      dirty = true;
    }
    return id;
  }

  function release(id) {
    id >>>= 0;
    if (closed || id < HANDLE_FIRST_DYNAMIC) return;
    const entry = slot(id);
    if (--entry.refs !== 0) {
      if (!entry.fresh && entry.object) dirty = true;
      return;
    }
    if (entry.fresh) {
      entry.fresh = false;
      if (entry.object) pendingStrong--;
    } else if (entry.object) {
      dirty = true;
    }
    entry.value = undefined;
    entry.weak = undefined;
    if (entry.generation < MAX_GENERATION) {
      entry.generation++;
      freeSlots.push(id & INDEX_MASK);
    } else {
      entry.generation = 0;
      resting.push(id & INDEX_MASK);
      dirty = true;
    }
  }

  function promoteInstance(hostId) {
    const list = escapable.get(hostId);
    if (!list) return;
    escapable.delete(hostId);
    for (const entry of list) {
      if (entry.refs > 0 && entry.weak) {
        const val = entry.weak.deref();
        if (val !== undefined) entry.value = val;
        entry.weak = undefined;
        dirty = true;
      }
    }
  }

  function collectDelay(nowMs) {
    return Math.max(
      0,
      lastCollect + Math.max(COLLECT_MS, COLLECT_COST_RATIO * lastCollectCost) - nowMs,
    );
  }

  function schedule(traceFn) {
    if (traceFn) traceHook = traceFn;
    if (collectTimer || (!dirty && pendingStrong === 0 && resting.length === 0)) return;
    const wait = collectDelay(now());
    collectTimer = scheduleTimer(() => {
      collectTimer = 0;
      if (closed) return;
      if (depth > 0) {
        schedule(traceHook);
        return;
      }
      collect(traceHook);
    }, wait);
  }

  function collect(traceFn) {
    const started = now();
    lastCollect = started;
    dirty = false;
    pendingStrong = 0;
    escapable.clear();
    depth++;
    try {
      activeEdges = [];
      // Emit stored GC edges for live host class peers.
      for (const [hostId, children] of gcRefs.entries()) {
        for (const childHandle of children) {
          activeEdges.push([0, hostId, 0, childHandle >>> 0]);
        }
      }
      const fn = traceFn ?? traceHook;
      if (typeof fn === "function") fn();

      const nextMirrors = new WeakMap();
      const counts = new Map();
      const classEdges = new Map();

      for (const [kind, owner, generation, rawId] of activeEdges) {
        const id = rawId >>> 0;
        const peerRef = kind === 0
          ? classPeers.get(owner)
          : kind === 2
            ? nodes.get(owner)
            : accessors.get(accessorKey(owner, generation));
        const peer = peerRef?.deref();
        if (!peer) continue;
        let entry;
        try {
          entry = slot(id);
        } catch {
          continue;
        }
        if (entry.refs === Infinity) continue;
        const val = entry.weak ? entry.weak.deref() : entry.value;
        if (val === undefined) continue;
        if ((typeof val !== "object" || val === null) && typeof val !== "function") continue;

        let held = nextMirrors.get(peer);
        if (!held) {
          held = [];
          nextMirrors.set(peer, held);
        }
        held.push(val);
        counts.set(id, (counts.get(id) ?? 0) + 1);
        if (kind === 0) {
          let owners = classEdges.get(id);
          if (!owners) {
            owners = [];
            classEdges.set(id, owners);
          }
          owners.push(owner);
        }
      }

      for (let i = HANDLE_FIRST_DYNAMIC; i < slots.length; i++) {
        const entry = slots[i];
        if (!entry || entry.refs === 0) continue;
        entry.fresh = false;
        const id = ((entry.generation << INDEX_BITS) | i) >>> 0;
        if (counts.get(id) === entry.refs) {
          if (!entry.weak && entry.value !== undefined) {
            entry.weak = new WeakRef(entry.value);
            entry.value = undefined;
          }
          const owners = classEdges.get(id);
          if (entry.weak && owners) {
            for (const owner of owners) {
              let list = escapable.get(owner);
              if (!list) {
                list = [];
                escapable.set(owner, list);
              }
              list.push(entry);
            }
          }
        } else if (entry.weak) {
          const val = entry.weak.deref();
          if (val !== undefined) entry.value = val;
          entry.weak = undefined;
        }
      }

      mirrors = nextMirrors;
      activeEdges = null;
    } finally {
      if (resting.length > 0) {
        freeSlots.push(...resting);
        resting.length = 0;
      }
      depth--;
      lastCollectCost = Math.max(0, now() - started);
    }
  }

  function boundary(body, traceFn, mayMutateClasses = true) {
    if (closed) return body();
    const outer = depth++ === 0;
    if (mayMutateClasses && classPeers.size > 0) dirty = true;
    try {
      return body();
    } finally {
      try {
        if (outer && !closed) {
          schedule(traceFn ?? traceHook);
        }
      } finally {
        depth--;
      }
    }
  }

  function registerClass(desc) {
    const classId = nextClassId++;
    const name = desc.name || `NativeClass${classId}`;
    const Constructor = function (...args) {
      if (!new.target && !desc.callable) {
        throw new TypeError(`${name} requires new`);
      }
      if (new.target && !desc.constructible) {
        throw new TypeError(`${name} is not constructible`);
      }
      if (!onHostCall) {
        throw new Error(`${name} requires onHostCall`);
      }
      const reqKind = new.target ? "construct" : "call";
      const res = onHostCall({
        kind: reqKind,
        classId,
        hostId: 0,
        memberId: 0,
        receiver: this,
        args,
        name,
      });
      if (new.target && res && typeof res === "object" && typeof res.hostId === "number") {
        return rememberWrapper(Object.create(Constructor.prototype), classId, res.hostId);
      }
      return res;
    };
    Object.defineProperty(Constructor, "name", { value: name });

    for (const member of desc.members ?? []) {
      const target = member.kind === "static" ? Constructor : Constructor.prototype;
      const invokeMember = function (...args) {
        if (!onHostCall) throw new Error(`${name}.${member.name} requires onHostCall`);
        const meta = wrapperMeta.get(this);
        return onHostCall({
          kind: member.kind,
          classId,
          hostId: meta ? meta.hostId : 0,
          memberId: member.memberId ?? 0,
          receiver: this,
          args,
          name: member.name,
        });
      };
      Object.defineProperty(invokeMember, "name", { value: member.name });
      const existing = Object.getOwnPropertyDescriptor(target, member.name) ?? {
        configurable: true,
        enumerable: false,
      };
      if (member.kind === "getter") {
        existing.get = invokeMember;
      } else if (member.kind === "setter") {
        existing.set = invokeMember;
      } else if (member.kind === "getter_setter") {
        existing.get = invokeMember;
        existing.set = invokeMember;
      } else {
        existing.value = invokeMember;
        existing.writable = true;
      }
      Object.defineProperty(target, member.name, existing);
    }

    classes.set(classId, { desc, Constructor });
    if (desc.installGlobal) {
      globalThis[name] = Constructor;
    }
    return classId;
  }

  function rememberWrapper(obj, classId, hostId) {
    wrapperMeta.set(obj, { classId, hostId });
    const ref = new WeakRef(obj);
    wrapperByHostId.set(hostId, ref);
    classPeers.set(hostId, ref);
    finalizers.register(obj, { classId, hostId });
    return obj;
  }

  function newNativeObject(classId, hostId) {
    const rec = classes.get(classId);
    if (!rec) throw new TypeError(`unregistered native class ${classId}`);
    return rememberWrapper(Object.create(rec.Constructor.prototype), classId, hostId);
  }

  function wrapNativeObject(classId, hostId) {
    const existing = wrapperByHostId.get(hostId)?.deref();
    if (existing) {
      const meta = wrapperMeta.get(existing);
      if (meta && meta.classId === classId) return existing;
    }
    return newNativeObject(classId, hostId);
  }

  function getNativeHostId(value, expectedClassId) {
    if (value === null || (typeof value !== "object" && typeof value !== "function")) {
      return 0;
    }
    const meta = wrapperMeta.get(value);
    if (!meta) return 0;
    if (expectedClassId !== 0 && meta.classId !== expectedClassId) return 0;
    promoteInstance(meta.hostId);
    return meta.hostId;
  }

  function setGcRefs(hostId, childHandles) {
    const normalized = childHandles.map(h => h >>> 0);
    if (normalized.length === 0) {
      gcRefs.delete(hostId);
    } else {
      gcRefs.set(hostId, normalized);
    }
    dirty = true;
  }

  function enqueueFinalized(classId, hostId) {
    finalizedQueue.push({ classId, hostId });
  }

  function drainFinalized() {
    finalizing = true;
    try {
      const drained = finalizedQueue.slice();
      finalizedQueue.length = 0;
      return drained;
    } finally {
      finalizing = false;
    }
  }

  function recordRejection(message, stack = null) {
    rejectionQueue.push({ message: String(message), stack: stack ? String(stack) : null });
  }

  function drainRejections() {
    const drained = rejectionQueue.slice();
    rejectionQueue.length = 0;
    return drained;
  }

  function encodeFinalizedQueue() {
    const items = drainFinalized();
    const out = new Uint8Array(items.length * 12);
    const dv = new DataView(out.buffer);
    for (let i = 0; i < items.length; i++) {
      const off = i * 12;
      dv.setUint32(off, items[i].classId >>> 0, true);
      const hid = BigInt(items[i].hostId);
      dv.setUint32(off + 4, Number(hid & 0xffffffffn), true);
      dv.setUint32(off + 8, Number((hid >> 32n) & 0xffffffffn), true);
    }
    return out;
  }

  function encodeRejectionQueue() {
    const items = drainRejections();
    const chunks = [];
    let total = 4;
    for (const item of items) {
      const msgBytes = textEncoder.encode(item.message);
      const stackBytes = item.stack ? textEncoder.encode(item.stack) : new Uint8Array(0);
      chunks.push({ msgBytes, stackBytes });
      total += 8 + msgBytes.byteLength + stackBytes.byteLength;
    }
    const out = new Uint8Array(total);
    const dv = new DataView(out.buffer);
    dv.setUint32(0, items.length, true);
    let at = 4;
    for (const { msgBytes, stackBytes } of chunks) {
      dv.setUint32(at, msgBytes.byteLength, true);
      at += 4;
      out.set(msgBytes, at);
      at += msgBytes.byteLength;
      dv.setUint32(at, stackBytes.byteLength, true);
      at += 4;
      out.set(stackBytes, at);
      at += stackBytes.byteLength;
    }
    return out;
  }

  function decodeClassDescBytes(bytes) {
    const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    let at = 0;
    const readU32 = () => {
      const v = dv.getUint32(at, true);
      at += 4;
      return v;
    };
    const readStr = () => {
      const len = readU32();
      const s = textDecoder.decode(bytes.subarray(at, at + len));
      at += len;
      return s;
    };
    const name = readStr();
    const flags = readU32();
    const memberCount = readU32();
    const kindNames = ["method", "getter", "setter", "getter_setter", "static"];
    const members = [];
    for (let i = 0; i < memberCount; i++) {
      const memberName = readStr();
      const kindTag = readU32();
      const memberId = readU32();
      const arity = readU32();
      members.push({
        name: memberName,
        kind: kindNames[kindTag] ?? "method",
        memberId,
        arity,
      });
    }
    return {
      name,
      callable: (flags & 1) !== 0,
      constructible: (flags & 2) !== 0,
      installGlobal: (flags & 4) !== 0,
      members,
    };
  }

  function decodeTag(v) {
    if (v === undefined) return 0;
    if (v === null) return 1;
    if (typeof v === "boolean") return 2;
    if (typeof v === "number") {
      if (Number.isInteger(v) && v >= -2147483648 && v <= 2147483647 && !Object.is(v, -0)) {
        return 3;
      }
      return 4;
    }
    if (typeof v === "string") return 5;
    if (typeof v === "symbol") return 6;
    if (typeof v === "bigint") return 7;
    if (typeof v === "function") return 9;
    if (v instanceof ArrayBuffer) return 10;
    if (ArrayBuffer.isView(v)) return 11;
    if (typeof v === "object") {
      if (wrapperMeta.has(v)) return 12;
      return 8;
    }
    return 13;
  }

  function valueOp(op, a, b, c, number) {
    // Wasm passes u32 arguments as signed i32: normalize to unsigned u32 once at entry
    // so handles with generation >= 2048 (high bit set) and pointers > 2 GiB never go negative.
    op >>>= 0;
    a >>>= 0;
    b >>>= 0;
    c >>>= 0;

    try {
      switch (op) {
        case OPS.TYPE_TAG:
          return decodeTag(get(a));

        case OPS.AS_BOOL: {
          const v = get(a);
          return typeof v === "boolean" ? (v ? 1 : 0) : NaN;
        }

        case OPS.AS_NUMBER: {
          const v = get(a);
          return typeof v === "number" ? v : NaN;
        }

        case OPS.STR_UTF16_LEN: {
          const v = get(a);
          return typeof v === "string" ? v.length : NaN;
        }

        case OPS.READ_UTF8: {
          const v = get(a);
          if (typeof v !== "string") return NaN;
          const dst = memBytes(b, c);
          const n = v.length;
          if (n <= 32 && n <= c) {
            let i = 0;
            for (let code; i < n && (code = v.charCodeAt(i)) < 0x80; i++) {
              dst[i] = code;
            }
            if (i === n) return n;
          }
          const { read, written } = textEncoder.encodeInto(v, dst);
          return read === n ? written : -n;
        }

        case OPS.BYTE_LENGTH: {
          const v = get(a);
          if (v instanceof ArrayBuffer) return v.byteLength;
          if (ArrayBuffer.isView(v)) return v.byteLength;
          return NaN;
        }

        case OPS.COPY_BYTES: {
          const v = get(a);
          let src;
          if (v instanceof ArrayBuffer) {
            src = new Uint8Array(v);
          } else if (ArrayBuffer.isView(v)) {
            src = new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
          } else {
            throw new TypeError("value is not an ArrayBuffer or TypedArray");
          }
          const dst = memBytes(b, c);
          const count = Math.min(src.byteLength, dst.byteLength);
          dst.set(src.subarray(0, count));
          return count;
        }

        case OPS.GET_PROP: {
          const target = get(a);
          const key = readUtf8FromMemory(b, c);
          return put(target?.[key]);
        }

        case OPS.RETAIN:
          return retain(a);

        case OPS.RELEASE:
          release(a);
          return 0;

        case OPS.NEW_NUMBER:
          return put(number);

        case OPS.NEW_STRING:
          return put(readUtf8FromMemory(b, c));

        case OPS.NEW_UINT8_ARRAY:
          return put(memBytes(b, c).slice());

        case OPS.NEW_ARRAY_BUFFER:
          return put(memBytes(b, c).slice().buffer);

        case OPS.SET_PROP: {
          const target = get(a);
          const key = readUtf8FromMemory(b, c);
          const valHandle = (number >>> 0);
          target[key] = get(valHandle);
          return 0;
        }

        case OPS.CALL_FN: {
          const callee = get(a);
          const receiver = get(number >>> 0);
          const argBytes = memBytes(b, c);
          const dv = new DataView(argBytes.buffer, argBytes.byteOffset, argBytes.byteLength);
          const argc = Math.floor(argBytes.byteLength / 4);
          const args = new Array(argc);
          for (let i = 0; i < argc; i++) {
            args[i] = get(dv.getUint32(i * 4, true));
          }
          return put(Reflect.apply(callee, receiver, args));
        }

        case OPS.WRAP_NATIVE: {
          const hostId = Number((BigInt(c) << 32n) | BigInt(b));
          const obj = number === 1
            ? wrapNativeObject(a, hostId)
            : newNativeObject(a, hostId);
          return put(obj);
        }

        case OPS.GET_NATIVE_HOST_ID: {
          const val = get(a);
          return getNativeHostId(val, b);
        }

        case OPS.SAME_VALUE:
          return Object.is(get(a), get(b)) ? 1 : 0;

        case OPS.TAKE_ERROR_MSG: {
          let message = "browser value operation failed";
          try {
            if (typeof error === "string") message = error;
            else if (typeof error?.message === "string") message = error.message;
          } catch {
            // Preserve fallback if error.message getter throws.
          }
          error = null;
          hasError = false;
          return put(message);
        }

        case OPS.TRACE_EDGE:
          activeEdges?.push([a, b, c, number >>> 0]);
          return 0;

        case OPS.PACK_PRIMITIVES: {
          const v = get(a);
          const entries = number !== 0;
          if (!entries && !Array.isArray(v)) return NaN;
          const outer = packing ? [scratch, scratchView] : null;
          if (outer) {
            scratch = new Uint8Array(1024);
            scratchView = new DataView(scratch.buffer);
            packedHandle = -1;
          }
          try {
            if (packedHandle !== a || packedMode !== number) {
              packedHandle = -1;
              packing = true;
              packedLength = packPrimitivesIntoScratch(v, entries);
              packedHandle = a;
              packedMode = number;
            }
            if (packedLength > c) return -packedLength;
            memBytes(b, packedLength).set(scratch.subarray(0, packedLength));
            packedHandle = -1;
            return packedLength;
          } finally {
            packing = Boolean(outer);
            if (outer) {
              [scratch, scratchView] = outer;
              packedHandle = -1;
            }
          }
        }

        case OPS.VM_CREATE:
          stopped = false;
          oom = false;
          return nextVmId++;

        case OPS.VM_DESTROY:
          dispose();
          return 0;

        case OPS.VM_STOP:
          stopped = true;
          return 0;

        case OPS.VM_IS_OOM:
          return oom ? 1 : 0;

        case OPS.VM_IS_FINALIZING:
          return finalizing ? 1 : 0;

        case OPS.VM_RUN_GC:
          collect(traceHook);
          if (typeof globalThis.gc === "function") globalThis.gc();
          return 0;

        case OPS.VM_DRAIN_MICROTASKS:
          return stopped ? 1 : 0;

        case OPS.VM_DRAIN_REJECTIONS: {
          if (pendingRejectionBytes === null) {
            pendingRejectionBytes = encodeRejectionQueue();
          }
          const len = pendingRejectionBytes.byteLength;
          if (len > c) return -len;
          memBytes(b, len).set(pendingRejectionBytes);
          pendingRejectionBytes = null;
          return len;
        }

        case OPS.REGISTER_CLASS: {
          const desc = decodeClassDescBytes(memBytes(b, c));
          return registerClass(desc);
        }

        case OPS.SET_GC_REFS: {
          const rawBytes = memBytes(b, c);
          const dv = new DataView(rawBytes.buffer, rawBytes.byteOffset, rawBytes.byteLength);
          const count = Math.floor(rawBytes.byteLength / 4);
          const children = new Array(count);
          for (let i = 0; i < count; i++) {
            children[i] = dv.getUint32(i * 4, true);
          }
          setGcRefs(number, children);
          return 0;
        }

        case OPS.DRAIN_FINALIZED: {
          if (pendingFinalizedBytes === null) {
            pendingFinalizedBytes = encodeFinalizedQueue();
          }
          const len = pendingFinalizedBytes.byteLength;
          if (len > c) return -len;
          memBytes(b, len).set(pendingFinalizedBytes);
          pendingFinalizedBytes = null;
          return len;
        }

        case OPS.EVAL_SCRIPT: {
          const source = readUtf8FromMemory(b, c);
          // Indirect eval evaluates in global scope and returns completion value.
          const evalResult = (0, eval)(source);
          return put(evalResult);
        }

        case OPS.EVAL_MODULE:
        case OPS.LOAD_CHUNK: {
          const rawBytes = memBytes(b, c);
          const dv = new DataView(rawBytes.buffer, rawBytes.byteOffset, rawBytes.byteLength);
          const specLen = dv.getUint32(0, true);
          const specifier = textDecoder.decode(rawBytes.subarray(4, 4 + specLen));
          const srcOff = 4 + specLen;
          const srcLen = dv.getUint32(srcOff, true);
          const source = textDecoder.decode(rawBytes.subarray(srcOff + 4, srcOff + 4 + srcLen));
          const evaluated = (0, eval)(source);
          moduleCache.set(specifier, evaluated);
          return put(evaluated);
        }

        case OPS.SUBMIT_PACKED_OPS: {
          const opsPayload = memBytes(b, c).slice();
          const reply = onHostCall
            ? onHostCall({ kind: "packed_op", vmId: a, payload: opsPayload })
            : new Uint8Array(0);
          return put(reply instanceof Uint8Array ? reply : new Uint8Array(0));
        }

        case OPS.INVALIDATE_MODULE: {
          const specifier = readUtf8FromMemory(b, c);
          moduleCache.delete(specifier);
          return 0;
        }

        default:
          throw new Error(`unknown bjs_web operation ${op}`);
      }
    } catch (caught) {
      error = caught;
      hasError = true;
      return EXCEPTION;
    }
  }

  function withHandles(values, body) {
    const ids = [];
    try {
      for (const value of values) ids.push(put(value));
      return body(ids);
    } finally {
      for (let i = ids.length - 1; i >= 0; i--) release(ids[i]);
    }
  }

  function result(id) {
    const normalized = id >>> 0;
    if (normalized === EXCEPTION || hasError) {
      if (normalized !== EXCEPTION) release(normalized);
      const err = error;
      const pending = hasError;
      error = null;
      hasError = false;
      throw pending ? err : new Error("bjs_web host operation failed");
    }
    try {
      return get(normalized);
    } finally {
      release(normalized);
    }
  }

  function ok(id) {
    if ((id >>> 0) === EXCEPTION || hasError) result(EXCEPTION);
  }

  function dispose() {
    if (closed) return;
    closed = true;
    stopped = true;
    if (collectTimer) {
      cancelTimer(collectTimer);
      collectTimer = 0;
    }
    slots.length = 0;
    freeSlots.length = 0;
    resting.length = 0;
    classes.clear();
    wrapperByHostId.clear();
    classPeers.clear();
    nodes.clear();
    accessors.clear();
    gcRefs.clear();
    escapable.clear();
    finalizedQueue.length = 0;
    rejectionQueue.length = 0;
    moduleCache.clear();
    mirrors = new WeakMap();
    dirty = false;
    pendingStrong = 0;
    error = null;
    hasError = false;
  }

  const imports = {
    tinto_bjs_value_op: (op, a, b, c, num) => valueOp(op, a, b, c, num),
    tinto_bjs_write_bytes: (op, a, ptr, len, num) => valueOp(op, a, ptr, len, num),
    tinto_bjs_read_bytes: (op, a, ptr, len, num) => valueOp(op, a, ptr, len, num),
  };

  return {
    imports,
    valueOp,
    put,
    get,
    slot,
    retain,
    release,
    with: withHandles,
    result,
    ok,
    boundary,
    collect,
    schedule,
    collectDelay,
    promoteInstance,
    registerClass,
    newNativeObject,
    wrapNativeObject,
    getNativeHostId,
    setGcRefs,
    enqueueFinalized,
    drainFinalized,
    recordRejection,
    drainRejections,
    unpackPrimitives,
    dispose,
    get retained() {
      let count = 0;
      for (let i = HANDLE_FIRST_DYNAMIC; i < slots.length; i++) {
        if (slots[i] && slots[i].refs > 0) count++;
      }
      return count;
    },
    get restingCount() {
      return resting.length;
    },
    get freeCount() {
      return freeSlots.length;
    },
    get closed() {
      return closed;
    },
    get isFinalizing() {
      return finalizing;
    },
    get lastCollectCost() {
      return lastCollectCost;
    },
    // Exposed for deterministic cycle-accounting tests.
    _debug: {
      slots,
      classPeers,
      nodes,
      accessors,
      get mirrors() {
        return mirrors;
      },
    },
  };
}
