const EventEmitter = require('bare-events')
const binding = require('./binding')

class Processor extends EventEmitter {
  constructor(opts = null) {
    super()

    this._handle = binding.init(opts)
    this._subscribed = false
  }

  get processed() {
    return binding.processed(this._handle)
  }

  get mode() {
    return binding.mode(this._handle)
  }

  get options() {
    return binding.options(this._handle)
  }

  push(data) {
    if (!(data instanceof Uint8Array)) {
      throw new TypeError('data must be a Uint8Array')
    }

    binding.push(this._handle, data)
  }

  flush() {
    return new Promise((resolve, reject) => {
      binding.flush(this._handle, (err, summary) => {
        if (err) reject(err)
        else resolve(summary)
      })
    })
  }

  destroy() {
    this._subscribed = false
    binding.destroy(this._handle)
  }

  _onframe(ev) {
    this.emit('frame', ev)
  }

  _newListener(name) {
    if (name === 'frame' && !this._subscribed) {
      binding.subscribeFrame(this._handle, this, this._onframe)
      this._subscribed = true
    }
  }

  _removeListener(name) {
    if (name === 'frame' && this._subscribed && this.listenerCount('frame') === 0) {
      this._subscribed = false
      binding.unsubscribeFrame(this._handle)
    }
  }
}

module.exports = exports = Processor

exports.Processor = Processor
exports.MODE_FNV1A = binding.MODE_FNV1A
exports.MODE_XOR = binding.MODE_XOR
