// PebbleWalker phone-side bridge.
// Bridges AppMessage <-> HTTP to a pocketwalker-server somewhere on the network.
//
// Flow:
//   watch -> READY        -> we GET /frame, then sendAppMessage(FRAME,FLAGS,CONTRAST)
//   watch -> BUTTON=...   -> we POST /button with the body
//   webviewclosed         -> we persist the server URL into localStorage

var DEFAULT_URL = 'http://192.168.1.100:8080';
var FRAME_BYTES = 96 * 64 / 4; // 2bpp packed
var serverUrl = localStorage.getItem('serverUrl') || DEFAULT_URL;

function rtrim(url) {
  return url.replace(/\/+$/, '');
}

function fetchFrame() {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', rtrim(serverUrl) + '/frame', true);
  xhr.responseType = 'arraybuffer';
  xhr.timeout = 4000;

  xhr.onload = function () {
    if (xhr.status !== 200 || !xhr.response) {
      sendError('http ' + xhr.status);
      return;
    }
    var buf = new Uint8Array(xhr.response);
    if (buf.length < 2 + FRAME_BYTES) {
      sendError('short frame');
      return;
    }

    var flags = buf[0];
    var contrast = buf[1];
    var pixels = new Array(FRAME_BYTES);
    for (var i = 0; i < FRAME_BYTES; ++i) pixels[i] = buf[2 + i];

    Pebble.sendAppMessage(
      { Frame: pixels, Flags: flags, Contrast: contrast },
      function () {},
      function (e) {
        console.log('sendAppMessage frame failed: ' + JSON.stringify(e));
      }
    );
  };

  xhr.onerror = function () { sendError('net err'); };
  xhr.ontimeout = function () { sendError('timeout'); };
  xhr.send();
}

function sendButton(body) {
  var xhr = new XMLHttpRequest();
  xhr.open('POST', rtrim(serverUrl) + '/button', true);
  xhr.timeout = 2000;
  xhr.setRequestHeader('Content-Type', 'text/plain');
  xhr.onerror = function () { sendError('btn net'); };
  xhr.ontimeout = function () { sendError('btn timeout'); };
  xhr.send(body);
}

function sendSteps(value) {
  if (value === undefined || value === null || value < 0) return;
  var xhr = new XMLHttpRequest();
  xhr.open('POST', rtrim(serverUrl) + '/steps/set', true);
  xhr.timeout = 4000;
  xhr.setRequestHeader('Content-Type', 'text/plain');
  xhr.onerror = function () { console.log('steps net error'); };
  xhr.ontimeout = function () { console.log('steps timeout'); };
  xhr.send(String(value));
}

function sendError(msg) {
  Pebble.sendAppMessage({ Error: msg }, function () {}, function () {});
}

Pebble.addEventListener('ready', function () {
  console.log('PebbleWalker JS ready, server=' + serverUrl);
});

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload;
  if (p.Ready !== undefined)  fetchFrame();
  if (p.Button !== undefined) sendButton(p.Button);
  if (p.Steps !== undefined)  sendSteps(p.Steps);
});

Pebble.addEventListener('showConfiguration', function () {
  var html =
    '<!doctype html><html><head><meta name="viewport" content="width=device-width">' +
    '<title>PebbleWalker</title><style>' +
    'body{font-family:sans-serif;padding:20px;}' +
    'input{width:100%;padding:8px;font-size:16px;box-sizing:border-box;}' +
    'button{margin-top:16px;padding:10px 20px;font-size:16px;}' +
    'label{font-weight:bold;display:block;margin-bottom:6px;}' +
    '</style></head><body>' +
    '<h2>PebbleWalker</h2>' +
    '<label for="u">Server URL</label>' +
    '<input id="u" type="url" value="' + serverUrl + '" placeholder="http://host:8080">' +
    '<p>Run <code>pocketwalker-server</code> on a host reachable from your phone, then enter its URL above (e.g. <code>http://192.168.1.42:8080</code>).</p>' +
    '<button onclick="save()">Save</button>' +
    '<script>' +
    'function save(){' +
    '  var v=document.getElementById("u").value.trim();' +
    '  var qp=location.search.indexOf("return_to=")>=0' +
    '    ?decodeURIComponent(location.search.split("return_to=")[1].split("&")[0])' +
    '    :"pebblejs://close#";' +
    '  location.href=qp+encodeURIComponent(JSON.stringify({serverUrl:v}));' +
    '}</script>' +
    '</body></html>';
  Pebble.openURL('data:text/html,' + encodeURIComponent(html));
});

Pebble.addEventListener('webviewclosed', function (e) {
  if (!e.response) return;
  try {
    var cfg = JSON.parse(decodeURIComponent(e.response));
    if (cfg.serverUrl) {
      serverUrl = cfg.serverUrl;
      localStorage.setItem('serverUrl', serverUrl);
      console.log('PebbleWalker JS server URL updated: ' + serverUrl);
    }
  } catch (err) {
    console.log('config parse error: ' + err);
  }
});
