'use strict';

const screenWrap = document.getElementById('screen-wrap');
const screen = document.getElementById('screen');
const status = document.getElementById('status');
const hint = document.getElementById('hint');
const videoStats = document.getElementById('video-stats');
const fullscreen = document.getElementById('fullscreen');
const shortcutBar = document.getElementById('shortcut-bar');
const specialKey = document.getElementById('special-key');
const sendSpecial = document.getElementById('send-special');
const releaseAll = document.getElementById('release-all');
const shortcutStatus = document.getElementById('shortcut-status');
const videoPresets = document.getElementById('video-presets');
const profileStatus = document.getElementById('profile-status');
const audioToggle = document.getElementById('audio-toggle');
const audioStatus = document.getElementById('audio-status');
const powerShort = document.getElementById('power-short');
const powerLong = document.getElementById('power-long');
const powerStatus = document.getElementById('power-status');
const pasteText = document.getElementById('paste-text');
const sendText = document.getElementById('send-text');
const cancelText = document.getElementById('cancel-text');
const pasteStatus = document.getElementById('paste-status');

const MAGIC0 = 0xa5;
const MAGIC1 = 0x5a;
const VERSION = 0x01;
const MAX_PAYLOAD = 64;
const MSG_KEY = 0x01;
const MSG_RELEASE_ALL = 0x03;
const MSG_MOUSE_ABS = 0x04;
const MSG_HELLO = 0x10;
const MSG_PING = 0x11;
const MSG_VIDEO_PROFILE = 0x12;
const MSG_POWER = 0x13;
const MSG_TEXT_KEYS = 0x14;
const MSG_TEXT_CANCEL = 0x15;
const KEY_PRESS = 0x01;
const KEY_RELEASE = 0x02;

const CHUNK_INIT = 0x01;
const CHUNK_KEY = 0x02;

const requestedWsPort = Number(new URLSearchParams(location.search).get('ws_port'));
const wsPort = Number.isInteger(requestedWsPort) &&
  requestedWsPort > 0 && requestedWsPort <= 65535
  ? requestedWsPort : 8081;

function wsUrl() {
  const scheme = location.protocol === 'https:' ? 'wss' : 'ws';
  let hostname = location.hostname;
  if (hostname.includes(':') && !hostname.startsWith('['))
    hostname = `[${hostname}]`;
  return `${scheme}://${hostname}:${wsPort}/`;
}

let socket = null;
let sequence = 0;
let mouseButtons = 0;
let pendingMouseX = 0;
let pendingMouseY = 0;
let pendingMouseWheel = 0;
let mouseDirty = false;
let lastAckAt = 0;
let shortcutTimer = 0;
let shortcutStatusTimer = 0;
let profileStatusTimer = 0;
let audioSocket = null;
let audioContext = null;
let audioWanted = false;
let audioNextTime = 0;
let audioRetryTimer = 0;
let powerStatusTimer = 0;
let powerWakeTimer = 0;
let pasteStatusTimer = 0;
let pasteAckTimer = 0;
let pastePendingSequence = null;
let pastePendingKind = '';
let pasteChunks = [];
let pasteCharacterCount = 0;
let pasteSkippedCount = 0;

/* --- MSE Low-Latency H.264 Player --- */
let videoSocket = null;
let videoRetryTimer = 0;
let mediaSource = null;
let mediaObjectUrl = '';
let sourceBuffer = null;
let mseQueue = [];
let currentGen = 0;
let waitingForKeyframe = true;
let statsBytes = 0;
let statsFrames = 0;

function pickMimeType() {
  const candidates = [
    'video/mp4; codecs="avc1.42e02a"',
    'video/mp4; codecs="avc1.42e028"',
    'video/mp4; codecs="avc1.42c028"',
    'video/mp4; codecs="avc1.64002a"',
    'video/mp4; codecs="avc1.42e01e"',
  ];
  if (!window.MediaSource) return '';
  for (const mime of candidates) {
    if (MediaSource.isTypeSupported(mime)) return mime;
  }
  return '';
}

function teardownMse() {
  mseQueue = [];
  sourceBuffer = null;
  waitingForKeyframe = true;
  if (mediaSource) {
    try {
      if (mediaSource.readyState === 'open')
        mediaSource.endOfStream();
    } catch {}
    mediaSource = null;
  }
  if (mediaObjectUrl) {
    URL.revokeObjectURL(mediaObjectUrl);
    mediaObjectUrl = '';
  }
  screen.removeAttribute('src');
  screen.load();
}

function trimAndCatchUp() {
  if (!sourceBuffer || sourceBuffer.updating || !screen.buffered.length)
    return;
  const start = screen.buffered.start(0);
  const end = screen.buffered.end(screen.buffered.length - 1);
  const lag = end - screen.currentTime;

  if (lag > 0.10) {
    screen.currentTime = Math.max(start, end - 0.015);
    screen.playbackRate = 1.0;
  } else if (lag > 0.035) {
    screen.playbackRate = 1.12;
  } else if (screen.playbackRate !== 1.0) {
    screen.playbackRate = 1.0;
  }

  if (screen.currentTime - start > 10) {
    try {
      sourceBuffer.remove(start, screen.currentTime - 3);
    } catch {}
  }
}

function pumpMseQueue() {
  if (!sourceBuffer || sourceBuffer.updating || !mseQueue.length)
    return;
  if (!mediaSource || mediaSource.readyState !== 'open')
    return;
  const item = mseQueue.shift();
  try {
    sourceBuffer.appendBuffer(item.bytes);
  } catch {
    resetMseWithInit(currentGen, null);
  }
}

function resetMseWithInit(gen, initBytes) {
  teardownMse();
  currentGen = gen;
  if (!initBytes) return;

  const mime = pickMimeType();
  if (!mime) {
    videoStats.textContent = '浏览器不支持 MSE H.264';
    return;
  }

  const ms = new MediaSource();
  mediaSource = ms;
  mediaObjectUrl = URL.createObjectURL(ms);
  screen.src = mediaObjectUrl;

  ms.addEventListener('sourceopen', () => {
    if (mediaSource !== ms) return;
    try {
      const sb = ms.addSourceBuffer(mime);
      sb.mode = 'segments';
      sourceBuffer = sb;
      sb.addEventListener('updateend', () => {
        if (sourceBuffer !== sb) return;
        trimAndCatchUp();
        pumpMseQueue();
      });
      sb.addEventListener('error', () => {
        if (sourceBuffer === sb) teardownMse();
      });
      mseQueue.unshift({ type: CHUNK_INIT, bytes: initBytes });
      pumpMseQueue();
      screen.play().catch(() => {});
    } catch {
      teardownMse();
    }
  });
}

function handleVideoPacket(buffer) {
  if (buffer.byteLength <= 5) return;
  const view = new DataView(buffer);
  const type = view.getUint8(0);
  const gen = view.getUint32(1, true);
  const payload = new Uint8Array(buffer, 5);

  statsBytes += payload.byteLength;
  if (type === CHUNK_INIT) {
    resetMseWithInit(gen, payload);
    return;
  }
  if (gen !== currentGen || !mediaSource)
    return;

  if (waitingForKeyframe) {
    if (type !== CHUNK_KEY) return;
    waitingForKeyframe = false;
  }

  if (mseQueue.length > 8) {
    if (type === CHUNK_KEY) {
      mseQueue = [{ type, bytes: payload }];
    } else {
      mseQueue = [];
      waitingForKeyframe = true;
      return;
    }
  } else {
    mseQueue.push({ type, bytes: payload });
  }
  statsFrames++;
  pumpMseQueue();
}

function connectVideo() {
  clearTimeout(videoRetryTimer);
  const ws = new WebSocket(wsUrl(), 'kvm-video-v1');
  videoSocket = ws;
  ws.binaryType = 'arraybuffer';

  ws.onmessage = (event) => {
    if (videoSocket === ws && event.data instanceof ArrayBuffer)
      handleVideoPacket(event.data);
  };
  ws.onclose = () => {
    if (videoSocket !== ws) return;
    videoSocket = null;
    teardownMse();
    videoRetryTimer = setTimeout(connectVideo, 1000);
  };
  ws.onerror = () => {};
}

setInterval(() => {
  const kbps = Math.round((statsBytes * 8) / 1000);
  const fps = statsFrames;
  statsBytes = 0;
  statsFrames = 0;
  if (screen.videoWidth && screen.videoHeight) {
    const lagMs = screen.buffered.length
      ? Math.max(0, Math.round((screen.buffered.end(screen.buffered.length - 1) - screen.currentTime) * 1000))
      : 0;
    videoStats.textContent = `H.264 ${screen.videoWidth}×${screen.videoHeight} · ${fps} fps · ${kbps} kbps · 缓冲 ${lagMs} ms`;
  } else {
    videoStats.textContent = '等待 H.264 视频流…';
  }
}, 1000);

/* --- Power / Audio / Control (shared protocol) --- */
function beginVideoWakeDelay() {
  clearTimeout(powerWakeTimer);
  powerShort.disabled = true;
  powerLong.disabled = true;
  powerStatus.textContent = '正在唤醒 99Pi 采集与 VAAPI…';
  powerWakeTimer = setTimeout(() => {
    powerShort.disabled = false;
    powerLong.disabled = false;
    powerStatus.textContent = '';
  }, 2500);
}

function requestPowerAction(action, label) {
  if (!send(MSG_POWER, [action])) {
    powerStatus.textContent = '控制通道未连接';
    return;
  }
  powerShort.disabled = true;
  powerLong.disabled = true;
  powerStatus.textContent = `已请求${label}`;
  clearTimeout(powerStatusTimer);
  powerStatusTimer = setTimeout(() => {
    powerShort.disabled = false;
    powerLong.disabled = false;
    powerStatus.textContent = '';
  }, action === 2 ? 5500 : 1000);
}

powerShort.addEventListener('click', () => requestPowerAction(1, '短按电源键'));
powerLong.addEventListener('click', () => {
  if (window.confirm('长按电源键将强制关闭电脑，未保存的数据可能丢失。确定继续吗？'))
    requestPowerAction(2, '强制关机');
});

function stopAudio() {
  audioWanted = false;
  clearTimeout(audioRetryTimer);
  if (audioSocket) {
    const ws = audioSocket;
    audioSocket = null;
    ws.close();
  }
  if (audioContext) {
    audioContext.close();
    audioContext = null;
  }
  audioNextTime = 0;
  audioToggle.textContent = '开启声音';
  audioToggle.classList.remove('active');
  audioToggle.setAttribute('aria-pressed', 'false');
  audioStatus.textContent = '';
}

function playAudioPacket(data) {
  if (!audioContext || data.byteLength <= 12) return;
  const view = new DataView(data);
  if (view.getUint8(0) !== 0x4b || view.getUint8(1) !== 0x56 ||
      view.getUint8(2) !== 0x41 || view.getUint8(3) !== 0x31)
    return;
  const sampleRate = view.getUint32(4, true);
  const channels = view.getUint8(8);
  const bits = view.getUint8(9);
  if (!sampleRate || (channels !== 1 && channels !== 2) || bits !== 16) return;
  const frames = Math.floor((data.byteLength - 12) / (2 * channels));
  if (!frames) return;
  const buffer = audioContext.createBuffer(channels, frames, sampleRate);
  for (let ch = 0; ch < channels; ch++) {
    const output = buffer.getChannelData(ch);
    for (let i = 0; i < frames; i++) {
      const offset = 12 + (i * channels + ch) * 2;
      output[i] = view.getInt16(offset, true) / 32768;
    }
  }
  const now = audioContext.currentTime;
  if (audioNextTime < now + 0.04 || audioNextTime > now + 0.35)
    audioNextTime = now + 0.08;
  const source = audioContext.createBufferSource();
  source.buffer = buffer;
  source.connect(audioContext.destination);
  source.start(audioNextTime);
  audioNextTime += frames / sampleRate;
}

function connectAudio() {
  if (!audioWanted) return;
  const ws = new WebSocket(wsUrl(), 'kvm-audio-v1');
  audioSocket = ws;
  ws.binaryType = 'arraybuffer';
  audioStatus.textContent = '声音连接中…';

  ws.onopen = () => {
    if (audioSocket !== ws) return;
    audioStatus.textContent = '声音已开启';
    audioToggle.textContent = '关闭声音';
    audioToggle.classList.add('active');
  };
  ws.onmessage = (event) => {
    if (audioSocket === ws && event.data instanceof ArrayBuffer)
      playAudioPacket(event.data);
  };
  ws.onerror = () => {
    if (audioSocket === ws) audioStatus.textContent = '声音连接错误';
  };
  ws.onclose = () => {
    if (audioSocket !== ws) return;
    audioSocket = null;
    audioNextTime = 0;
    if (audioWanted) {
      audioStatus.textContent = '声音已断开，正在重连…';
      audioRetryTimer = setTimeout(connectAudio, 1500);
    }
  };
}

audioToggle.addEventListener('click', async () => {
  if (audioWanted) {
    stopAudio();
    return;
  }
  try {
    audioContext = new AudioContext({ latencyHint: 'interactive' });
    await audioContext.resume();
    audioWanted = true;
    audioToggle.setAttribute('aria-pressed', 'true');
    connectAudio();
  } catch (error) {
    stopAudio();
    audioStatus.textContent = `无法开启声音：${error.message}`;
  }
});

function crc16(data, start, length) {
  let crc = 0xffff;
  for (let i = start; i < start + length; i++) {
    crc ^= data[i] << 8;
    for (let bit = 0; bit < 8; bit++)
      crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
  }
  return crc;
}

function frame(type, payload = []) {
  if (payload.length > MAX_PAYLOAD) throw new Error('payload too large');
  const out = new Uint8Array(9 + payload.length);
  out[0] = MAGIC0;
  out[1] = MAGIC1;
  out[2] = VERSION;
  out[3] = type;
  out[4] = sequence++ & 0xff;
  out[5] = payload.length & 0xff;
  out[6] = (payload.length >> 8) & 0xff;
  out.set(payload, 7);
  const crc = crc16(out, 2, 5 + payload.length);
  out[7 + payload.length] = crc & 0xff;
  out[8 + payload.length] = (crc >> 8) & 0xff;
  return out;
}

function sendTracked(type, payload = []) {
  if (!socket || socket.readyState !== WebSocket.OPEN) return null;
  if (socket.bufferedAmount > 65536) return null;
  const packet = frame(type, payload);
  socket.send(packet);
  return packet[4];
}

function send(type, payload = []) {
  return sendTracked(type, payload) !== null;
}

function setStatus(text, online) {
  status.textContent = text;
  status.className = online ? 'online' : 'offline';
}

function connectControl() {
  const ws = new WebSocket(wsUrl(), 'kvm-v1');
  socket = ws;
  ws.binaryType = 'arraybuffer';

  ws.onopen = () => {
    lastAckAt = Date.now();
    setStatus('级联控制通道已连接', true);
    hint.hidden = true;
    send(MSG_HELLO);
    beginVideoWakeDelay();
  };

  ws.onclose = () => {
    if (socket !== ws) return;
    socket = null;
    setStatus('已断开，正在重连…', false);
    hint.hidden = false;
    lastAckAt = 0;
    mouseButtons = 0;
    pendingMouseX = 0;
    pendingMouseY = 0;
    pendingMouseWheel = 0;
    mouseDirty = false;
    clearTimeout(powerWakeTimer);
    resetPasteTransfer();
    cancelText.disabled = true;
    powerShort.disabled = true;
    powerLong.disabled = true;
    setTimeout(connectControl, 1500);
  };

  ws.onerror = () => {
    if (socket === ws) setStatus('连接错误', false);
  };
  ws.onmessage = (event) => {
    lastAckAt = Date.now();
    if (event.data instanceof ArrayBuffer)
      handleServerFrame(event.data);
  };
}

videoPresets.addEventListener('click', (event) => {
  const button = event.target.closest('button[data-profile]');
  if (!button) return;
  const profile = Number(button.dataset.profile);
  if (!send(MSG_VIDEO_PROFILE, [profile])) {
    profileStatus.textContent = '控制通道未连接';
    return;
  }
  const buttons = videoPresets.querySelectorAll('button[data-profile]');
  buttons.forEach((item) => { item.disabled = true; });
  profileStatus.textContent = `正在切换到${button.textContent}…`;
  clearTimeout(profileStatusTimer);
  profileStatusTimer = setTimeout(() => {
    buttons.forEach((item) => { item.disabled = false; });
    profileStatus.textContent = '';
  }, 2500);
});

function modifiers(event) {
  return (event.ctrlKey ? 0x01 : 0) |
         (event.shiftKey ? 0x02 : 0) |
         (event.altKey ? 0x04 : 0) |
         (event.metaKey ? 0x08 : 0);
}

const usage = {
  Escape: 0x29, Enter: 0x28, Tab: 0x2b, Space: 0x2c,
  Backspace: 0x2a, CapsLock: 0x39, Insert: 0x49, Delete: 0x4c,
  Home: 0x4a, End: 0x4d, PageUp: 0x4b, PageDown: 0x4e,
  ArrowRight: 0x4f, ArrowLeft: 0x50, ArrowDown: 0x51, ArrowUp: 0x52,
  PrintScreen: 0x46, ScrollLock: 0x47, Pause: 0x48,
  NumpadDivide: 0x54, NumpadMultiply: 0x55, NumpadSubtract: 0x56,
  NumpadAdd: 0x57, NumpadEnter: 0x58, NumpadDecimal: 0x63,
  ControlLeft: 0xe0, ShiftLeft: 0xe1, AltLeft: 0xe2, MetaLeft: 0xe3,
  ControlRight: 0xe4, ShiftRight: 0xe5, AltRight: 0xe6, MetaRight: 0xe7,
  Minus: 0x2d, Equal: 0x2e, BracketLeft: 0x2f, BracketRight: 0x30,
  Backslash: 0x31, Semicolon: 0x33, Quote: 0x34, Backquote: 0x35,
  Comma: 0x36, Period: 0x37, Slash: 0x38,
};
for (let i = 1; i <= 12; i++) usage[`F${i}`] = 0x39 + i;
for (let i = 0; i <= 9; i++) usage[`Digit${i}`] = i === 0 ? 0x27 : 0x1d + i;
for (let i = 0; i < 26; i++) usage[`Key${String.fromCharCode(65 + i)}`] = 0x04 + i;
for (let i = 0; i <= 9; i++) usage[`Numpad${i}`] = 0x59 + i;

function sendKey(action, event) {
  const keyUsage = usage[event.code];
  if (keyUsage === undefined) return;
  const mods = modifiers(event);
  send(MSG_KEY, [action, mods, keyUsage >= 0xe0 ? 0 : keyUsage]);
}

function asciiKey(character) {
  const code = character.charCodeAt(0);
  if (code >= 0x61 && code <= 0x7a) return [0, 0x04 + code - 0x61];
  if (code >= 0x41 && code <= 0x5a) return [0x02, 0x04 + code - 0x41];
  if (code >= 0x31 && code <= 0x39) return [0, 0x1e + code - 0x31];
  if (character === '0') return [0, 0x27];
  if (character === '\n' || character === '\r') return [0, 0x28];
  if (character === '\t') return [0, 0x2b];
  if (character === ' ') return [0, 0x2c];
  const punctuation = {
    '-': [0, 0x2d], '_': [0x02, 0x2d], '=': [0, 0x2e], '+': [0x02, 0x2e],
    '[': [0, 0x2f], '{': [0x02, 0x2f], ']': [0, 0x30], '}': [0x02, 0x30],
    '\\': [0, 0x31], '|': [0x02, 0x31], ';': [0, 0x33], ':': [0x02, 0x33],
    "'": [0, 0x34], '"': [0x02, 0x34], '`': [0, 0x35], '~': [0x02, 0x35],
    ',': [0, 0x36], '<': [0x02, 0x36], '.': [0, 0x37], '>': [0x02, 0x37],
    '/': [0, 0x38], '?': [0x02, 0x38], '!': [0x02, 0x1e], '@': [0x02, 0x1f],
    '#': [0x02, 0x20], '$': [0x02, 0x21], '%': [0x02, 0x22], '^': [0x02, 0x23],
    '&': [0x02, 0x24], '*': [0x02, 0x25], '(': [0x02, 0x26], ')': [0x02, 0x27],
  };
  return punctuation[character] || null;
}

function setPasteStatus(text, duration = 0) {
  clearTimeout(pasteStatusTimer);
  pasteStatus.textContent = text;
  if (duration > 0) {
    pasteStatusTimer = setTimeout(() => {
      pasteStatus.textContent = '';
      cancelText.disabled = true;
    }, duration);
  }
}

function resetPasteTransfer() {
  clearTimeout(pasteAckTimer);
  pasteAckTimer = 0;
  pastePendingSequence = null;
  pastePendingKind = '';
  pasteChunks = [];
}

function failPasteTransfer(message) {
  resetPasteTransfer();
  send(MSG_TEXT_CANCEL);
  cancelText.disabled = true;
  setPasteStatus(message);
}

function waitForPasteAck(seq, kind) {
  pastePendingSequence = seq;
  pastePendingKind = kind;
  clearTimeout(pasteAckTimer);
  pasteAckTimer = setTimeout(() => failPasteTransfer('后端确认超时，已取消输入'), 2000);
}

function sendNextPasteChunk() {
  if (!pasteChunks.length) {
    const duration = pasteCharacterCount * 30 + 1000;
    resetPasteTransfer();
    setPasteStatus(`正在输入 ${pasteCharacterCount} 个字符${pasteSkippedCount ? `，跳过 ${pasteSkippedCount} 个不支持字符` : ''}`, duration);
    return;
  }
  const seq = sendTracked(MSG_TEXT_KEYS, pasteChunks[0]);
  if (seq === null) {
    failPasteTransfer('发送队列失败，请重试');
    return;
  }
  waitForPasteAck(seq, 'chunk');
}

function handlePasteAck(ackSeq, ackStatus) {
  if (pastePendingSequence === null || ackSeq !== pastePendingSequence) return;
  const kind = pastePendingKind;
  clearTimeout(pasteAckTimer);
  pasteAckTimer = 0;
  pastePendingSequence = null;
  pastePendingKind = '';
  if (ackStatus !== 0) {
    failPasteTransfer('后端拒绝了文本队列');
    return;
  }
  if (kind === 'cancel') {
    setTimeout(sendNextPasteChunk, 40);
  } else if (kind === 'chunk') {
    pasteChunks.shift();
    sendNextPasteChunk();
  }
}

function handleServerFrame(buffer) {
  const data = new Uint8Array(buffer);
  if (data.length < 9 || data[0] !== MAGIC0 || data[1] !== MAGIC1 || data[2] !== VERSION)
    return;
  const plen = data[5] | (data[6] << 8);
  if (data.length !== plen + 9 ||
      crc16(data, 2, 5 + plen) !== (data[7 + plen] | (data[8 + plen] << 8)))
    return;
  if (data[3] === 0x80 && plen === 2) {
    if (pastePendingSequence !== null)
      handlePasteAck(data[7], data[8]);
    if (data[8] === 0) setStatus('级联在线（99Pi 已接管）', true);
    else if (pastePendingSequence === null) setStatus('等待 99Pi 节点上线…', false);
  }
}

sendText.addEventListener('click', () => {
  const normalized = pasteText.value.replace(/\r\n?/g, '\n');
  const keys = [];
  let skipped = 0;
  for (const ch of normalized) {
    const k = asciiKey(ch);
    if (k) keys.push(k); else skipped++;
  }
  if (!keys.length) {
    setPasteStatus(skipped ? '没有可发送的 ASCII 字符' : '请先输入文本');
    return;
  }
  if (!socket || socket.readyState !== WebSocket.OPEN) {
    setPasteStatus('控制通道未连接');
    return;
  }
  resetPasteTransfer();
  pasteChunks = [];
  for (let off = 0; off < keys.length; off += 32)
    pasteChunks.push(keys.slice(off, off + 32).flat());
  pasteCharacterCount = keys.length;
  pasteSkippedCount = skipped;
  pasteText.value = '';
  cancelText.disabled = false;
  setPasteStatus('正在初始化文本队列…');
  const seq = sendTracked(MSG_TEXT_CANCEL);
  if (seq === null) { failPasteTransfer('无法初始化文本队列'); return; }
  waitForPasteAck(seq, 'cancel');
});

cancelText.addEventListener('click', () => {
  resetPasteTransfer();
  if (send(MSG_TEXT_CANCEL)) setPasteStatus('已取消并释放按键', 1200);
  else setPasteStatus('控制通道未连接');
  cancelText.disabled = true;
});

function isEditableTarget(target) {
  return target instanceof HTMLInputElement ||
         target instanceof HTMLTextAreaElement ||
         target instanceof HTMLSelectElement || target?.isContentEditable;
}

function setShortcutStatus(text) {
  shortcutStatus.textContent = text;
  clearTimeout(shortcutStatusTimer);
  shortcutStatusTimer = setTimeout(() => { shortcutStatus.textContent = ''; }, 1200);
}

function sendShortcut(mods, keyUsage, label) {
  if (!socket || socket.readyState !== WebSocket.OPEN) {
    setShortcutStatus('控制通道未连接');
    return;
  }
  clearTimeout(shortcutTimer);
  send(MSG_RELEASE_ALL);
  send(MSG_KEY, [KEY_PRESS, mods & 0xff, keyUsage & 0xff]);
  shortcutTimer = setTimeout(() => {
    send(MSG_RELEASE_ALL);
    shortcutTimer = 0;
  }, 100);
  setShortcutStatus(`已发送 ${label}`);
  screenWrap.focus();
}

function addSpecialKey(label, mods, keyUsage) {
  const opt = document.createElement('option');
  opt.value = `${mods}:${keyUsage}`;
  opt.textContent = label;
  specialKey.appendChild(opt);
}
addSpecialKey('Esc', 0, usage.Escape);
addSpecialKey('Delete', 0, usage.Delete);
addSpecialKey('Pause/Break', 0, usage.Pause);
addSpecialKey('Scroll Lock', 0, usage.ScrollLock);
for (let i = 1; i <= 12; i++) addSpecialKey(`F${i}`, 0, usage[`F${i}`]);
for (let i = 1; i <= 12; i++) addSpecialKey(`Ctrl+Alt+F${i}`, 0x05, usage[`F${i}`]);
addSpecialKey('Ctrl+Alt+Backspace', 0x05, usage.Backspace);

shortcutBar.addEventListener('click', (event) => {
  const btn = event.target.closest('button[data-mods][data-usage]');
  if (!btn) return;
  sendShortcut(Number(btn.dataset.mods), Number(btn.dataset.usage), btn.textContent);
});

sendSpecial.addEventListener('click', () => {
  const [mods, keyUsage] = specialKey.value.split(':').map(Number);
  sendShortcut(mods, keyUsage, specialKey.selectedOptions[0].textContent);
});

releaseAll.addEventListener('click', () => {
  clearTimeout(shortcutTimer);
  shortcutTimer = 0;
  mouseButtons = 0;
  pendingMouseWheel = 0;
  mouseDirty = false;
  if (send(MSG_RELEASE_ALL)) setShortcutStatus('已释放全部按键');
  else setShortcutStatus('控制通道未连接');
  screenWrap.focus();
});

window.addEventListener('keydown', (event) => {
  if (isEditableTarget(event.target) || event.repeat) return;
  sendKey(KEY_PRESS, event);
  event.preventDefault();
});

window.addEventListener('keyup', (event) => {
  if (isEditableTarget(event.target)) return;
  sendKey(KEY_RELEASE, event);
  event.preventDefault();
});

function clampAbsolute(value) {
  return Math.max(0, Math.min(32767, Math.round(value)));
}

function displayedVideoRect() {
  const box = screen.getBoundingClientRect();
  if (!box.width || !box.height) return null;
  const sourceWidth = screen.videoWidth;
  const sourceHeight = screen.videoHeight;
  if (!sourceWidth || !sourceHeight) return box;
  const scale = Math.min(box.width / sourceWidth, box.height / sourceHeight);
  const width = sourceWidth * scale;
  const height = sourceHeight * scale;
  return {
    left: box.left + (box.width - width) / 2,
    top: box.top + (box.height - height) / 2,
    width,
    height,
  };
}

function absolutePoint(event, clampToVideo = false) {
  const rect = displayedVideoRect();
  if (!rect) return null;
  let x = event.clientX - rect.left;
  let y = event.clientY - rect.top;
  const outside = x < 0 || y < 0 || x > rect.width || y > rect.height;
  if (outside && !clampToVideo) return null;
  x = Math.max(0, Math.min(rect.width, x));
  y = Math.max(0, Math.min(rect.height, y));
  return {
    x: clampAbsolute((x / rect.width) * 32767),
    y: clampAbsolute((y / rect.height) * 32767),
  };
}

function sendAbsoluteMouse(x, y, wheel = 0) {
  return send(MSG_MOUSE_ABS, [
    x & 0xff, (x >> 8) & 0xff,
    y & 0xff, (y >> 8) & 0xff,
    wheel & 0xff, mouseButtons,
  ]);
}

function queueAbsolute(point, wheel = 0) {
  if (!point) return;
  pendingMouseX = point.x;
  pendingMouseY = point.y;
  pendingMouseWheel = Math.max(-127, Math.min(127, pendingMouseWheel + wheel));
  mouseDirty = true;
}

function sendButtonTransition(event, clampToVideo = false) {
  const point = absolutePoint(event, clampToVideo);
  if (!point) return;
  pendingMouseX = point.x;
  pendingMouseY = point.y;
  if (sendAbsoluteMouse(pendingMouseX, pendingMouseY, pendingMouseWheel)) {
    pendingMouseWheel = 0;
    mouseDirty = false;
  } else {
    mouseDirty = true;
  }
}

function flushMouse() {
  if (!mouseDirty) return;
  if (!sendAbsoluteMouse(pendingMouseX, pendingMouseY, pendingMouseWheel)) return;
  pendingMouseWheel = 0;
  mouseDirty = false;
}

screen.addEventListener('pointerdown', (event) => {
  screenWrap.focus();
  if (screen.paused) screen.play().catch(() => {});
  if (!absolutePoint(event)) { event.preventDefault(); return; }
  screen.setPointerCapture?.(event.pointerId);
  if (event.button === 0) mouseButtons |= 0x01;
  if (event.button === 1) mouseButtons |= 0x04;
  if (event.button === 2) mouseButtons |= 0x02;
  sendButtonTransition(event);
  event.preventDefault();
});

screen.addEventListener('pointermove', (event) => {
  queueAbsolute(absolutePoint(event));
  event.preventDefault();
});

function releasePointer(event) {
  if (event.type === 'pointercancel') mouseButtons = 0;
  else {
    if (event.button === 0) mouseButtons &= ~0x01;
    if (event.button === 1) mouseButtons &= ~0x04;
    if (event.button === 2) mouseButtons &= ~0x02;
  }
  sendButtonTransition(event, true);
  event.preventDefault();
}

screen.addEventListener('pointerup', releasePointer);
screen.addEventListener('pointercancel', releasePointer);
screen.addEventListener('wheel', (event) => {
  queueAbsolute(absolutePoint(event), event.deltaY < 0 ? 1 : -1);
  event.preventDefault();
}, { passive: false });
screen.addEventListener('contextmenu', (event) => event.preventDefault());

window.addEventListener('blur', () => {
  clearTimeout(shortcutTimer);
  shortcutTimer = 0;
  mouseButtons = 0;
  pendingMouseWheel = 0;
  mouseDirty = false;
  send(MSG_RELEASE_ALL);
});

setInterval(flushMouse, 16);
setInterval(() => {
  if (!socket || socket.readyState !== WebSocket.OPEN) return;
  if (pastePendingSequence === null) send(MSG_PING);
  if (Date.now() - lastAckAt > 5000) socket.close();
}, 1000);

fullscreen.addEventListener('click', () => {
  if (document.fullscreenElement) document.exitFullscreen();
  else screenWrap.requestFullscreen?.();
});

connectControl();
connectVideo();
