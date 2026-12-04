const test = require('brittle')
const Processor = require('.')

function fnv1a(seed, bytes) {
  let hash = (2166136261 ^ seed) >>> 0
  for (let i = 0; i < bytes.length; i++) {
    hash = Math.imul(hash ^ bytes[i], 16777619) >>> 0
  }
  return hash
}

function xorFold(seed, bytes) {
  let acc = (5381 + seed) >>> 0
  for (let i = 0; i < bytes.length; i++) {
    acc = (((acc << 5) + acc) ^ bytes[i]) >>> 0
  }
  return acc
}

test('constants, default options, and nullable fields', (t) => {
  t.is(Processor.MODE_FNV1A, 1)
  t.is(Processor.MODE_XOR, 2)

  const proc = new Processor()
  t.teardown(() => proc.destroy())

  t.is(proc.mode, Processor.MODE_FNV1A)
  t.is(proc.processed, 0)
  t.alike(proc.options, {
    mode: Processor.MODE_FNV1A,
    seed: 0,
    label: null
  })

  const explicitNulls = new Processor({ mode: null, seed: null, label: null })
  t.teardown(() => explicitNulls.destroy())

  t.alike(explicitNulls.options, {
    mode: Processor.MODE_FNV1A,
    seed: 0,
    label: null
  })

  const configured = new Processor({
    mode: Processor.MODE_XOR,
    seed: 42,
    label: 'ingress'
  })
  t.teardown(() => configured.destroy())

  t.is(configured.mode, Processor.MODE_XOR)
  t.alike(configured.options, {
    mode: Processor.MODE_XOR,
    seed: 42,
    label: 'ingress'
  })
})

test('options validation rejects out-of-range values', async (t) => {
  await t.exception.all(() => new Processor({ seed: 70000 }), /RangeError|uint16/)
  await t.exception.all(() => new Processor({ mode: 99 }), /RangeError|digest mode/)
  // 257 would wrap to 1 (MODE_FNV1A) if it were narrowed to the 8-bit enum before the check.
  await t.exception.all(() => new Processor({ mode: 257 }), /RangeError|digest mode/)
  // Numbers no uint32_t holds, checked before any native read (with or without NDEBUG).
  await t.exception.all(() => new Processor({ mode: 1.5 }), /RangeError|digest mode/)
  await t.exception.all(() => new Processor({ mode: -1 }), /RangeError|digest mode/)
  await t.exception.all(() => new Processor({ mode: 2 ** 32 + 1 }), /RangeError|digest mode/)
  await t.exception.all(() => new Processor({ seed: -1 }), /RangeError|uint16/)
  await t.exception.all(() => new Processor({ seed: 1.5 }), /RangeError|uint16/)
  await t.exception.all(() => new Processor({ seed: NaN }), /RangeError|uint16/)
  // The wrong JS type is a TypeError, not a native read.
  await t.exception.all(() => new Processor({ mode: '1' }), /TypeError|numbers/)
  await t.exception.all(() => new Processor({ label: 5 }), /TypeError|string/)
  // A primitive in place of the options object.
  await t.exception.all(() => new Processor(5), /TypeError|object/)
  await t.exception.all(() => new Processor('fast'), /TypeError|object/)

  // Each option is looked up once: the value checked is the value used.
  let lookups = 0
  const tricky = new Processor({
    get label() {
      lookups++
      return lookups === 1 ? 'once' : 5
    }
  })
  t.teardown(() => tricky.destroy())
  t.is(lookups, 1)
  t.is(tricky.options.label, 'once')
})

test('cross-thread frame channel and owned Uint8Array delivery', async (t) => {
  const proc = new Processor({ seed: 7, label: 'stream' })
  t.teardown(() => proc.destroy())

  const received = []
  const done = new Promise((resolve) => {
    proc.on('frame', (ev) => {
      received.push(ev)
      if (received.length === 2) resolve()
    })
  })

  const first = new Uint8Array([1, 2, 3, 4])
  const second = new Uint8Array([10, 20])

  proc.push(first)
  // Mutating the caller's buffer after push() must not affect the owned copy.
  first[0] = 255
  proc.push(second)

  await done

  const d1 = fnv1a(7, new Uint8Array([1, 2, 3, 4]))
  const d2 = fnv1a(7, second)

  t.alike(received[0], {
    seq: 1,
    digest: d1,
    data: new Uint8Array([1, 2, 3, 4])
  })
  t.alike(received[1], {
    seq: 2,
    digest: d2,
    data: new Uint8Array([10, 20])
  })

  const summary = await proc.flush()
  const expectedRolling = (Math.imul(d1, 31) ^ d2) >>> 0

  t.alike(summary, {
    processed: 2,
    rollingDigest: expectedRolling,
    label: 'stream'
  })
  t.is(proc.processed, 2)
})

test('lazy unsubscribe and resubscribe on same channel', async (t) => {
  const proc = new Processor({ mode: Processor.MODE_XOR, seed: 3 })
  t.teardown(() => proc.destroy())

  // Count what native code delivers, not only what reaches the listener: subscribing hands
  // native code `_onframe`, so wrap it before the first listener.
  let delivered = 0
  const onframe = proc._onframe
  proc._onframe = function (ev) {
    delivered++
    return onframe.call(this, ev)
  }

  let count = 0
  const onFrame = () => {
    count++
  }

  proc.on('frame', onFrame)
  proc.push(new Uint8Array([4, 5]))

  // Hold the JS thread so the worker has queued this frame for dispatch before off(): the
  // channel then has to drop it on dispatch, as nothing is attached any more.
  const until = Date.now() + 200
  while (Date.now() < until) continue

  proc.off('frame', onFrame)

  // Frames queued before and after off() are counted in summary, not delivered while unsubscribed.
  proc.push(new Uint8Array([9, 8, 7]))
  const mid = await proc.flush()
  // flush() and frames use different thread-safe functions: give the frame queue a few more
  // loop turns to drain before resubscribing (a frame still queued then may legitimately dispatch).
  await new Promise((resolve) => setTimeout(resolve, 50))
  t.is(mid.processed, 2)
  t.is(delivered, 0)
  t.is(count, 0)

  // Resubscribing reuses the channel and delivers subsequent frames.
  const nextFrame = new Promise((resolve) => {
    proc.once('frame', resolve)
  })
  proc.push(new Uint8Array([5, 6]))

  const ev = await nextFrame
  t.is(ev.seq, 3)
  t.is(ev.digest, xorFold(3, new Uint8Array([5, 6])))
  t.alike(ev.data, new Uint8Array([5, 6]))
  t.is(delivered, 1)
})

test('destroy is idempotent and guards closed methods, getters, and flush', async (t) => {
  const proc = new Processor({ label: 'ephemeral' })

  proc.destroy()
  proc.destroy()

  await t.exception(() => proc.processed, /Processor is destroyed/)
  await t.exception(() => proc.mode, /Processor is destroyed/)
  await t.exception(() => proc.options, /Processor is destroyed/)
  await t.exception(() => proc.push(new Uint8Array([1])), /Processor is destroyed/)
  await t.exception(() => proc.on('frame', () => {}), /Processor is destroyed/)
  await t.exception(() => proc.flush(), /Processor is destroyed/)
})
