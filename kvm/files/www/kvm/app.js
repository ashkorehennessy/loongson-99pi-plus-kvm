'use strict';

const screenWrap = document.getElementById('screen-wrap');
const screen = document.getElementById('screen');
const status = document.getElementById('status');
const hint = document.getElementById('hint');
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
const cascadeLock = document.getElementById('cascade-lock');
const cascadeLink = document.getElementById('cascade-link');

const MAGIC0 = 0xa5;
const MAGIC1 = 0x5a;
const VERSION = 0x01;
const MAX_PAYLOAD = 64;
const MSG_KEY = 0x01;
const MSG_MOUSE = 0x02;
const MSG_RELEASE_ALL = 0x03;
const MSG_MOUSE_ABS = 0x04;
const MSG_HELLO = 0x10;
const MSG_PING = 0x11;
const MSG_VIDEO_PROFILE = 0x12;
const MSG_POWER = 0x13;
const MSG_TEXT_KEYS = 0x14;
const MSG_TEXT_CANCEL = 0x15;
const MSG_MODE_LOCKED = 0x82;
const KEY_PRESS = 0x01;
const KEY_RELEASE = 0x02;

let socket = null;
let cascadeLocked = false;
let connectRetryTimer = 0;
let sequence = 0;
let mouseButtons = 0;
let pendingMouseX = 0;
let pendingMouseY = 0;
let pendingMouseWheel = 0;
let mouseDirty = false;
let lastAckAt = 0;
let shortcutTimer = 0;
let shortcutStatusTimer = 0;
let streamRetryTimer = 0;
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
const requestedStreamPort = Number(new URLSearchParams(location.search)
  .get('stream_port'));
const streamPort = Number.isInteger(requestedStreamPort) &&
  requestedStreamPort > 0 && requestedStreamPort <= 65535
  ? requestedStreamPort : 8080;

function streamOrigin() {
  let hostname = location.hostname;
  if (hostname.includes(':') && !hostname.startsWith('['))
    hostname = `[${hostname}]`;
  return `http://${hostname}:${streamPort}`;
}

function beginVideoWakeDelay() {
  clearTimeout(powerWakeTimer);
  powerShort.disabled = true;
  powerLong.disabled = true;
  powerStatus.textContent = '正在唤醒视频和 HDMI…';
  powerWakeTimer = setTimeout(() => {
    powerShort.disabled = false;
    powerLong.disabled = false;
    powerStatus.textContent = '';
  }, 3000);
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

powerShort.addEventListener('click', () => {
  requestPowerAction(1, '短按电源键');
});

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
  if (!audioContext || data.byteLength <= 12)
    return;

  const view = new DataView(data);
  if (view.getUint8(0) !== 0x4b || view.getUint8(1) !== 0x56 ||
      view.getUint8(2) !== 0x41 || view.getUint8(3) !== 0x31)
    return;

  const sampleRate = view.getUint32(4, true);
  const channels = view.getUint8(8);
  const bits = view.getUint8(9);
  if (!sampleRate || (channels !== 1 && channels !== 2) || bits !== 16)
    return;

  const frames = Math.floor((data.byteLength - 12) / (2 * channels));
  if (!frames)
    return;
  const buffer = audioContext.createBuffer(channels, frames, sampleRate);
  for (let channel = 0; channel < channels; channel++) {
    const output = buffer.getChannelData(channel);
    for (let frameIndex = 0; frameIndex < frames; frameIndex++) {
      const offset = 12 + (frameIndex * channels + channel) * 2;
      output[frameIndex] = view.getInt16(offset, true) / 32768;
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
  if (!audioWanted)
    return;
  const scheme = location.protocol === 'https:' ? 'wss' : 'ws';
  const ws = new WebSocket(`${scheme}://${location.hostname}:8082/`,
                           'kvm-audio-v1');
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
  const packetSequence = packet[4];
  socket.send(packet);
  return packetSequence;
}

function send(type, payload = []) {
  return sendTracked(type, payload) !== null;
}

function setStatus(text, online) {
  status.textContent = text;
  status.className = online ? 'online' : 'offline';
}

function loadStream(delay = 0) {
  clearTimeout(streamRetryTimer);
  streamRetryTimer = setTimeout(() => {
    if (!socket || socket.readyState !== WebSocket.OPEN)
      return;
    screen.src = `${streamOrigin()}/stream?advance_headers=1&dual_final_frames=1&client=${Date.now()}`;
  }, delay);
}

function setCascadeLocked(locked, hubUrl = '') {
  if (locked) {
    cascadeLocked = true;
    clearTimeout(connectRetryTimer);
    connectRetryTimer = 0;
    clearTimeout(streamRetryTimer);
    streamRetryTimer = 0;
    clearTimeout(powerWakeTimer);
    screen.removeAttribute('src');
    stopAudio();
    if (socket) {
      const ws = socket;
      socket = null;
      ws.close();
    }
    if (hubUrl && /^https?:\/\//i.test(hubUrl)) {
      cascadeLink.href = hubUrl;
      cascadeLink.hidden = false;
    } else {
      cascadeLink.hidden = true;
    }
    cascadeLock.hidden = false;
    setStatus('已由上级网关接管', false);
    return;
  }

  if (!cascadeLocked)
    return;
  cascadeLocked = false;
  cascadeLock.hidden = true;
  connect();
}

async function pollModeStatus() {
  try {
    const response = await fetch('status.json', { cache: 'no-store' });
    if (!response.ok) return false;
    const data = await response.json();
    if (data && data.mode === 'cascade') {
      setCascadeLocked(true, data.hub_url || '');
      return true;
    }
    setCascadeLocked(false);
    return false;
  } catch {
    return cascadeLocked;
  }
}

function connect() {
  if (cascadeLocked)
    return;
  clearTimeout(connectRetryTimer);
  connectRetryTimer = 0;
  const scheme = location.protocol === 'https:' ? 'wss' : 'ws';
  const ws = new WebSocket(`${scheme}://${location.hostname}:8081/`, 'kvm-v1');
  socket = ws;
  ws.binaryType = 'arraybuffer';

  ws.onopen = () => {
    if (cascadeLocked) {
      ws.close();
      return;
    }
    lastAckAt = Date.now();
    setStatus('控制通道已连接', true);
    hint.hidden = true;
    send(MSG_HELLO);
    beginVideoWakeDelay();
    loadStream();
  };

  ws.onclose = () => {
    if (socket !== ws) return;
    socket = null;
    setStatus(cascadeLocked ? '已由上级网关接管' : '已断开，正在重连…', false);
    hint.hidden = false;
    clearTimeout(streamRetryTimer);
    screen.removeAttribute('src');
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
    if (!cascadeLocked)
      connectRetryTimer = setTimeout(connect, 1500);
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

screen.addEventListener('error', () => {
  loadStream(1500);
});

videoPresets.addEventListener('click', (event) => {
  const button = event.target.closest('button[data-profile]');
  if (!button)
    return;

  const profile = Number(button.dataset.profile);
  if (!send(MSG_VIDEO_PROFILE, [profile])) {
    profileStatus.textContent = '控制通道未连接';
    return;
  }

  const buttons = videoPresets.querySelectorAll('button[data-profile]');
  buttons.forEach((item) => { item.disabled = true; });
  profileStatus.textContent = `正在切换到${button.textContent}…`;
  screen.removeAttribute('src');
  loadStream(1800);

  clearTimeout(profileStatusTimer);
  profileStatusTimer = setTimeout(() => {
    buttons.forEach((item) => { item.disabled = false; });
    profileStatus.textContent = '';
  }, 3000);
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
  const payload = [action, mods, keyUsage >= 0xe0 ? 0 : keyUsage];
  send(MSG_KEY, payload);
}

function asciiKey(character) {
  const code = character.charCodeAt(0);
  if (code >= 0x61 && code <= 0x7a)
    return [0, 0x04 + code - 0x61];
  if (code >= 0x41 && code <= 0x5a)
    return [0x02, 0x04 + code - 0x41];
  if (code >= 0x31 && code <= 0x39)
    return [0, 0x1e + code - 0x31];
  if (character === '0') return [0, 0x27];
  if (character === '\n' || character === '\r') return [0, 0x28];
  if (character === '\t') return [0, 0x2b];
  if (character === ' ') return [0, 0x2c];

  const punctuation = {
    '-': [0, 0x2d], '_': [0x02, 0x2d],
    '=': [0, 0x2e], '+': [0x02, 0x2e],
    '[': [0, 0x2f], '{': [0x02, 0x2f],
    ']': [0, 0x30], '}': [0x02, 0x30],
    '\\': [0, 0x31], '|': [0x02, 0x31],
    ';': [0, 0x33], ':': [0x02, 0x33],
    "'": [0, 0x34], '"': [0x02, 0x34],
    '`': [0, 0x35], '~': [0x02, 0x35],
    ',': [0, 0x36], '<': [0x02, 0x36],
    '.': [0, 0x37], '>': [0x02, 0x37],
    '/': [0, 0x38], '?': [0x02, 0x38],
    '!': [0x02, 0x1e], '@': [0x02, 0x1f],
    '#': [0x02, 0x20], '$': [0x02, 0x21],
    '%': [0x02, 0x22], '^': [0x02, 0x23],
    '&': [0x02, 0x24], '*': [0x02, 0x25],
    '(': [0x02, 0x26], ')': [0x02, 0x27],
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

function waitForPasteAck(sequence, kind) {
  pastePendingSequence = sequence;
  pastePendingKind = kind;
  clearTimeout(pasteAckTimer);
  pasteAckTimer = setTimeout(() => {
    failPasteTransfer('后端确认超时，已取消输入');
  }, 2000);
}

function sendNextPasteChunk() {
  if (!pasteChunks.length) {
    const duration = pasteCharacterCount * 30 + 1000;
    resetPasteTransfer();
    setPasteStatus(`正在输入 ${pasteCharacterCount} 个字符${pasteSkippedCount ? `，跳过 ${pasteSkippedCount} 个不支持字符` : ''}`,
                   duration);
    return;
  }

  const sequenceNumber = sendTracked(MSG_TEXT_KEYS, pasteChunks[0]);
  if (sequenceNumber === null) {
    failPasteTransfer('发送队列失败，请重试');
    return;
  }
  waitForPasteAck(sequenceNumber, 'chunk');
}

function handlePasteAck(acknowledgedSequence, ackStatus) {
  if (pastePendingSequence === null ||
      acknowledgedSequence !== pastePendingSequence)
    return;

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
    // Let the all-keys-up report settle before starting the first batch.
    setTimeout(sendNextPasteChunk, 40);
    return;
  }
  if (kind === 'chunk') {
    pasteChunks.shift();
    sendNextPasteChunk();
  }
}

function handleServerFrame(buffer) {
  const data = new Uint8Array(buffer);
  if (data.length < 9 || data[0] !== MAGIC0 || data[1] !== MAGIC1 ||
      data[2] !== VERSION)
    return;
  const payloadLength = data[5] | (data[6] << 8);
  if (data.length !== payloadLength + 9 ||
      crc16(data, 2, 5 + payloadLength) !==
        (data[7 + payloadLength] | (data[8 + payloadLength] << 8)))
    return;
  if (data[3] === 0x80 && payloadLength === 2)
    handlePasteAck(data[7], data[8]);
  if (data[3] === MSG_MODE_LOCKED) {
    const hubUrl = new TextDecoder().decode(data.slice(7, 7 + payloadLength));
    setCascadeLocked(true, hubUrl);
  }
}

sendText.addEventListener('click', () => {
  const normalized = pasteText.value.replace(/\r\n?/g, '\n');
  const keys = [];
  let skipped = 0;

  for (const character of normalized) {
    const key = asciiKey(character);
    if (key) keys.push(key);
    else skipped++;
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
  for (let offset = 0; offset < keys.length; offset += 32) {
    pasteChunks.push(keys.slice(offset, offset + 32).flat());
  }
  pasteCharacterCount = keys.length;
  pasteSkippedCount = skipped;
  pasteText.value = '';
  cancelText.disabled = false;
  setPasteStatus('正在初始化文本队列…');
  const cancelSequence = sendTracked(MSG_TEXT_CANCEL);
  if (cancelSequence === null) {
    failPasteTransfer('无法初始化文本队列');
    return;
  }
  waitForPasteAck(cancelSequence, 'cancel');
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
  shortcutStatusTimer = setTimeout(() => {
    shortcutStatus.textContent = '';
  }, 1200);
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
  const option = document.createElement('option');
  option.value = `${mods}:${keyUsage}`;
  option.textContent = label;
  specialKey.appendChild(option);
}

addSpecialKey('Esc', 0, usage.Escape);
addSpecialKey('Delete', 0, usage.Delete);
addSpecialKey('Pause/Break', 0, usage.Pause);
addSpecialKey('Scroll Lock', 0, usage.ScrollLock);
for (let i = 1; i <= 12; i++) addSpecialKey(`F${i}`, 0, usage[`F${i}`]);
for (let i = 1; i <= 12; i++)
  addSpecialKey(`Ctrl+Alt+F${i}`, 0x05, usage[`F${i}`]);
addSpecialKey('Ctrl+Alt+Backspace', 0x05, usage.Backspace);

shortcutBar.addEventListener('click', (event) => {
  const button = event.target.closest('button[data-mods][data-usage]');
  if (!button) return;
  sendShortcut(Number(button.dataset.mods), Number(button.dataset.usage),
               button.textContent);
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
  if (isEditableTarget(event.target)) return;
  if (event.repeat) return;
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

function displayedImageRect() {
  const box = screen.getBoundingClientRect();
  if (!box.width || !box.height)
    return null;

  const sourceWidth = screen.naturalWidth;
  const sourceHeight = screen.naturalHeight;
  if (!sourceWidth || !sourceHeight)
    return box;

  const scale = Math.min(box.width / sourceWidth,
                         box.height / sourceHeight);
  const width = sourceWidth * scale;
  const height = sourceHeight * scale;
  return {
    left: box.left + (box.width - width) / 2,
    top: box.top + (box.height - height) / 2,
    width,
    height,
  };
}

function absolutePoint(event, clampToImage = false) {
  const rect = displayedImageRect();
  if (!rect)
    return null;

  let x = event.clientX - rect.left;
  let y = event.clientY - rect.top;
  const outside = x < 0 || y < 0 || x > rect.width || y > rect.height;
  if (outside && !clampToImage)
    return null;

  x = Math.max(0, Math.min(rect.width, x));
  y = Math.max(0, Math.min(rect.height, y));
  return {
    x: clampAbsolute(x / rect.width * 32767),
    y: clampAbsolute(y / rect.height * 32767),
  };
}

function sendAbsoluteMouse(x, y, wheel = 0) {
  const xBytes = [x & 0xff, (x >> 8) & 0xff];
  const yBytes = [y & 0xff, (y >> 8) & 0xff];
  return send(MSG_MOUSE_ABS,
              [...xBytes, ...yBytes, wheel & 0xff, mouseButtons]);
}

function queueAbsolute(point, wheel = 0) {
  if (!point)
    return;
  pendingMouseX = point.x;
  pendingMouseY = point.y;
  pendingMouseWheel = Math.max(-127, Math.min(127,
                                               pendingMouseWheel + wheel));
  mouseDirty = true;
}

function queueAbsoluteFromEvent(event, wheel = 0) {
  queueAbsolute(absolutePoint(event), wheel);
}

function sendButtonTransition(event, clampToImage = false) {
  const point = absolutePoint(event, clampToImage);
  if (!point)
    return;

  pendingMouseX = point.x;
  pendingMouseY = point.y;

  // Button edges must not be coalesced with movement. A quick press and
  // release can both occur within the 16 ms movement interval; retaining
  // only the newest state would otherwise discard the press completely.
  if (sendAbsoluteMouse(pendingMouseX, pendingMouseY, pendingMouseWheel)) {
    pendingMouseWheel = 0;
    mouseDirty = false;
  } else {
    mouseDirty = true;
  }
}

function flushMouse() {
  if (!mouseDirty)
    return;

  if (!sendAbsoluteMouse(pendingMouseX, pendingMouseY, pendingMouseWheel))
    return;

  pendingMouseWheel = 0;
  mouseDirty = false;
}

screen.addEventListener('pointerdown', (event) => {
  screenWrap.focus();
  if (!absolutePoint(event)) {
    event.preventDefault();
    return;
  }
  screen.setPointerCapture?.(event.pointerId);
  if (event.button === 0) mouseButtons |= 0x01;
  if (event.button === 1) mouseButtons |= 0x04;
  if (event.button === 2) mouseButtons |= 0x02;
  sendButtonTransition(event);
  event.preventDefault();
});

screen.addEventListener('pointermove', (event) => {
  queueAbsoluteFromEvent(event);
  event.preventDefault();
});

function releasePointer(event) {
  if (event.type === 'pointercancel') mouseButtons = 0;
  else {
    if (event.button === 0) mouseButtons &= ~0x01;
    if (event.button === 1) mouseButtons &= ~0x04;
    if (event.button === 2) mouseButtons &= ~0x02;
  }
  // The pointer may be released over a letterbox bar after being pressed
  // inside the video. Clamp only this release to the nearest image edge so
  // the remote host never retains a stuck mouse button.
  sendButtonTransition(event, true);
  event.preventDefault();
}

screen.addEventListener('pointerup', releasePointer);
screen.addEventListener('pointercancel', releasePointer);
screen.addEventListener('wheel', (event) => {
  queueAbsoluteFromEvent(event, event.deltaY < 0 ? 1 : -1);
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

// Keep the 115200-baud UART from being flooded by high-polling-rate mice.
setInterval(flushMouse, 16);
setInterval(() => {
  if (!socket || socket.readyState !== WebSocket.OPEN)
    return;
  // The daemon currently has a one-frame response slot per client. Avoid a
  // heartbeat ACK replacing the text-transfer ACK we are waiting for.
  if (pastePendingSequence === null)
    send(MSG_PING);
  if (Date.now() - lastAckAt > 5000)
    socket.close();
}, 1000);

fullscreen.addEventListener('click', () => {
  if (document.fullscreenElement) document.exitFullscreen();
  else screenWrap.requestFullscreen?.();
});

setInterval(pollModeStatus, 3000);
pollModeStatus().then((locked) => {
  if (!locked) connect();
});
