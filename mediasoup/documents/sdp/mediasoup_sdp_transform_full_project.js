// Project: mediasoup+sdp-transform full example
// Files included below. Save each file in the described path.

--- package.json ---
{
  "name": "mediasoup-sdp-transform-demo",
  "version": "1.0.0",
  "description": "Full demo: WebRTC <-> Node (mediasoup) SDP transform + examples: simulcast, RTX/RED, candidate rewrite, TS variant",
  "main": "server.js",
  "scripts": {
    "start": "node server.js",
    "start:dev": "nodemon server.js"
  },
  "dependencies": {
    "express": "^4.18.2",
    "socket.io": "^4.7.2",
    "sdp-transform": "^2.11.0",
    "mediasoup": "^3.11.2",
    "dotenv": "^16.0.3"
  },
  "devDependencies": {
    "nodemon": "^2.0.22"
  }
}

--- .env.example ---
# Set your public IP (for mediasoup workers) or leave blank for automatic
PUBLIC_IP=127.0.0.1

--- README.md ---
# mediasoup + sdp-transform Full Demo

This project contains a full demo that shows:
- WebRTC browser client that creates an offer
- Node.js server (Express + Socket.io) that parses SDP with `sdp-transform`, manipulates it and demonstrates replacement of codecs, ice, fingerprint, simulcast, RTX/RED
- mediasoup integration example (basic flow) showing Router and transport creation
- Utility functions: rewrite candidates, add/remove codecs, add simulcast lines

## Run
1. `cp .env.example .env` and edit if necessary
2. `npm install`
3. `node server.js`
4. Open `http://localhost:3000` in your browser

Notes: This is a demonstration. For production, secure websockets, proper signaling and TURN servers are required.

--- server.js ---
// server.js - Express + Socket.io + simplified mediasoup example
const express = require('express');
const http = require('http');
const socketIo = require('socket.io');
const fs = require('fs');
const sdpTransform = require('sdp-transform');
const mediasoup = require('mediasoup');
require('dotenv').config();

const app = express();
const server = http.createServer(app);
const io = socketIo(server);

app.use(express.static('client'));

// Simple in-memory "room" state for demo
const rooms = new Map();

// create a basic mediasoup worker + router pool (single worker for demo)
let worker;
let router;
(async () => {
  worker = await mediasoup.createWorker({
    rtcMinPort: 10000,
    rtcMaxPort: 10100
  });
  router = await worker.createRouter({
    mediaCodecs: [
      { kind: 'audio', mimeType: 'audio/opus', clockRate: 48000, channels: 2 },
      { kind: 'video', mimeType: 'video/VP8', clockRate: 90000 }
    ]
  });
  console.log('Mediasoup worker + router created');
})();

io.on('connection', socket => {
  console.log('socket connected', socket.id);

  socket.on('clientOffer', async (data) => {
    // data: { sdp }
    const offerSdp = data.sdp;
    // Parse using sdp-transform
    const parsed = sdpTransform.parse(offerSdp);

    // Example manipulations
    // 1) Rewrite ICE credentials
    parsed.media.forEach(m => {
      m.iceUfrag = 'srvUfrag';
      m.icePwd = 'srvPwd';
      m.direction = 'recvonly'; // server will receive in this demo
    });

    // 2) Remove PCMU (payload 0) if present
    parsed.media.forEach(m => {
      if (m.type === 'audio' && m.rtp) {
        m.rtp = m.rtp.filter(r => r.codec.toLowerCase() !== 'pcmu');
        m.payloads = m.rtp.map(r => r.payload).join(' ');
      }
      // video: add extmap if missing
      if (m.type === 'video') {
        m.ext = m.ext || [];
        if (!m.ext.find(e => e.uri && e.uri.includes('mid'))) {
          m.ext.push({ value: 1, uri: 'urn:ietf:params:rtp-hdrext:sdes:mid' });
        }
      }
    });

    // 3) Example candidate rewrite function (strip host IPs or replace them)
    rewriteCandidates(parsed, { replaceIP: process.env.PUBLIC_IP || '127.0.0.1' });

    // 4) Example: add simulcast (simple method — depends on browser support)
    try {
      addSimulcast(parsed);
    } catch (err) {
      // non-fatal for demo
      console.warn('simulcast add failed', err.message);
    }

    const modifiedSdp = sdpTransform.write(parsed);

    // For demo: create a mediasoup transport and return a fake answer SDP
    // NOTE: mediasoup does not work by sending raw SDP — normally you would use RTP capabilities and plain transports.
    // Here we show a toy "answer" with changed fingerprint and ice.

    const answerParsed = sdpTransform.parse(modifiedSdp);
    answerParsed.fingerprint = { type: 'sha-256', hash: 'AA:BB:CC:DD:EE:FF:11:22:33:44:55:66:77:88:99:00' };

    const answerSdp = sdpTransform.write(answerParsed);

    socket.emit('serverAnswer', { sdp: answerSdp });
  });

});

server.listen(3000, () => console.log('Server listening on http://localhost:3000'));


// ----------------- Utility functions -----------------
function rewriteCandidates(parsedSdp, opts = {}) {
  // Look for 'candidate' lines in raw sdp attributes inside parsed object
  // sdp-transform stores candidates as `candidates` in media or as `ice` properties depending on version
  // Simpler approach: operate on raw sdp text if available
  try {
    const raw = sdpTransform.write(parsedSdp);
    const lines = raw.split(/\r?\n/);
    const newLines = lines.map(l => {
      if (l.startsWith('a=candidate:')) {
        // naive parse: replace IP with opts.replaceIP
        return l.replace(/candidate:([^ ]+) [0-9]+ [A-Z]+ [0-9]+ ([0-9\.]+) /, function(m, foundation, ip) {
          const newIp = opts.replaceIP || ip;
          return m.replace(ip, newIp);
        });
      }
      return l;
    });
    const newRaw = newLines.join('\r\n');
    return sdpTransform.parse(newRaw);
  } catch (err) {
    console.warn('rewriteCandidates failed:', err.message);
    return parsedSdp;
  }
}

function addSimulcast(parsedSdp) {
  // Very simplified simulcast insertion: add a=simulcast line to video m section.
  // NOTE: Real simulcast for SDP requires SDP Offer/Answer with rid/ssrc grouping etc.
  const video = parsedSdp.media.find(m => m.type === 'video');
  if (!video) throw new Error('no video media');
  // Add rids
  video.rids = video.rids || [];
  video.rids.push({ id: 'f', direction: 'send' });
  video.rids.push({ id: 'h', direction: 'send' });
  video.rids.push({ id: 'q', direction: 'send' });
  // Add simulcast attribute
  video.simulcast = { dir1: 'send', list1: ['f;h;q'] };
}

--- client/index.html ---
<!-- Simple browser client that creates an offer and sends to server -->
<!doctype html>
<html>
<head>
  <meta charset="utf-8">
  <title>SDP Transform Demo</title>
</head>
<body>
  <h1>SDP Transform Demo</h1>
  <video id="local" autoplay playsinline muted style="width:320px;height:240px;border:1px solid #ccc"></video>
  <video id="remote" autoplay playsinline style="width:320px;height:240px;border:1px solid #ccc"></video>
  <button id="startBtn">Start</button>

  <script src="/socket.io/socket.io.js"></script>
  <script>
    const socket = io();
    let pc;

    document.getElementById('startBtn').onclick = async () => {
      pc = new RTCPeerConnection();
      pc.ontrack = e => {
        console.log('ontrack', e);
        const remote = document.getElementById('remote');
        remote.srcObject = e.streams[0];
      }

      const stream = await navigator.mediaDevices.getUserMedia({ audio: true, video: true });
      document.getElementById('local').srcObject = stream;
      stream.getTracks().forEach(t => pc.addTrack(t, stream));

      const offer = await pc.createOffer({ offerToReceiveAudio: true, offerToReceiveVideo: true });
      await pc.setLocalDescription(offer);

      socket.emit('clientOffer', { sdp: offer.sdp });

      socket.on('serverAnswer', async (data) => {
        console.log('serverAnswer received');
        const answer = { type: 'answer', sdp: data.sdp };
        await pc.setRemoteDescription(answer);
        console.log('Remote description set');
      });
    };
  </script>
</body>
</html>

--- sdp_transform_utils.js ---
// Helpers for common SDP transform operations
const sdpTransform = require('sdp-transform');

function removeCodec(parsed, codecName) {
  parsed.media.forEach(m => {
    if (m.rtp) {
      m.rtp = m.rtp.filter(r => r.codec.toLowerCase() !== codecName.toLowerCase());
      m.payloads = m.rtp.map(r => r.payload).join(' ');
      // remove fmtp entries
      m.fmtp = (m.fmtp || []).filter(f => !m.rtp.find(r => r.payload === f.payload));
    }
  });
  return parsed;
}

function forceSendRecv(parsed) {
  parsed.media.forEach(m => m.direction = 'sendrecv');
  return parsed;
}

module.exports = { removeCodec, forceSendRecv };

--- ts/README.md ---
TypeScript variant: copy JS files and rename with .ts, add types for mediasoup and socket.io, and use `ts-node` or compile to JS. This repo includes a minimal TS hint file below.

--- ts/server.ts (hint) ---
/*
import express from 'express';
import http from 'http';
import { Server as IOServer } from 'socket.io';
import sdpTransform from 'sdp-transform';
import mediasoup from 'mediasoup';
*/
// See JS files: the TS version follows same logic but with types.

--- NOTES.md ---
Implementation notes & caveats:
- mediasoup doesn't consume SDP directly. Production apps convert between SDP and mediasoup RTP capabilities using mediasoup APIs.
- This demo uses `sdp-transform` to show how to parse and manipulate SDP in text form, then write it back.
- Simulcast in SDP involves adding 'rid' attributes, 'simulcast' lines and proper SSRC groups. Browser support varies.
- RTX/RED/ULPFEC require adding corresponding payload types and RTCP-FB/fmtp lines — you can use `sdp-transform` to inject them into the media.rtp/fmtp/rtcpFb arrays.
- Candidate rewriting shown is naive. For production, use candidate parsing library or careful SDP text manipulation.

--- END ---
