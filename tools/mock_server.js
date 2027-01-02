// Serves firmware/web with a simulated ride, to work on the pages without a bike.
// Usage: node mock_server.js [PORT] [SECONDS_ALREADY_RIDDEN]
const http = require('http'), fs = require('fs'), path = require('path');
const web = path.join(__dirname, '..', 'web');
const port = Number(process.argv[2] || 8080);
const pages = {'/': 'hud.html', '/settings': 'settings.html', '/wifi': 'wifi.html', '/rides': 'rides.html', '/keys': 'keys.html'};
const gears = [7500, 8700, 9900, 11100, 12300, 13800, 15300, 16800, 18600, 20400, 22200, 24000,
  26100, 28200, 30300, 32400, 34900, 37400, 39900, 42400, 45400, 48400, 51400, 54900];
let settings = {gears, start: 12, hill: 100, share: 50, ftp: 220, kg: 75, vibrate: 1, bc2: 0};
let samples = [], km = 0, m = 0, climb = 0, joules = 0, speed = 0, ride = 1, auto = 85, training = false, ended = {count: 0, seconds: 0, distance: 0, ok: true};
const standard = [18, 16, 19, 17, 20, 21, 22, 64, 242, 242, 242, 0, 241, 241, 241, 0, 24, 25];
let keys = [...standard], long = keys.map(() => 0);
let wifi = {name: 'Shiftling 514', host: 'shiftling-514', connected: true, ssid: 'Beispiel-WLAN', ip: '192.168.1.50', rssi: -58, setup: false, state: 'idle'};

function step() {
  const t = samples.length, g = 3 * Math.sin(t / 140) + 2 * Math.sin(t / 47);
  const w = Math.max(0, 175 + 22 * g + 25 * Math.sin(t / 9) + 30 * (Math.random() - 0.5));
  speed = Math.max(8, 31 - 3.2 * g) / 3.6;
  km += speed / 1000;
  m += speed * g / 100;
  climb += Math.max(0, speed * g / 100);
  joules += w;
  samples.push({km, m, w, g, c: 84 + 5 * Math.sin(t / 20), gear: Math.round(13 - g)});
}
for (let i = 0; i < Number(process.argv[3] || 1500); ++i) step();
setInterval(step, 1000);

http.createServer((req, res) => {
  const url = new URL(req.url, 'http://x');
  const json = data => { res.setHeader('Content-Type', 'application/json'); res.end(JSON.stringify(data)); };
  if (pages[url.pathname]) {
    res.setHeader('Content-Type', 'text/html');
    return res.end(fs.readFileSync(path.join(web, pages[url.pathname])));
  }
  if (req.method === 'POST' && !req.headers['x-shiftling']) { res.statusCode = 403; return res.end('forbidden'); }
  if (url.pathname === '/api/live') {
    const s = samples[samples.length - 1] || {w: 0, c: 0, g: 0, gear: 12};
    return json({ride, samples: samples.length, seconds: samples.length, gear: s.gear, gears: gears.length, auto, training, ended,
      ratio: gears[s.gear - 1] / 1e4, power: Math.round(s.w), cadence: Math.round(s.c), grade: s.g, speed: speed * 3.6,
      distance: km * 1000, climb, kj: joules / 1000, average: samples.length ? joules / samples.length : 0,
      ftp: settings.ftp, kickr: true, controls: true, app: true, buttons: false, battery: 60});
  }
  if (url.pathname === '/api/history') {
    const part = samples.slice(Number(url.searchParams.get('from')), Number(url.searchParams.get('from')) + 1200);
    const out = Buffer.alloc(part.length * 12);
    part.forEach((s, i) => {
      out.writeUInt32LE(Math.round(s.km * 1e4), i * 12);
      out.writeInt16LE(Math.round(s.m * 10), i * 12 + 4);
      out.writeInt16LE(Math.round(s.w), i * 12 + 6);
      out.writeInt16LE(Math.round(s.g * 100), i * 12 + 8);
      out[i * 12 + 10] = s.c;
      out[i * 12 + 11] = s.gear;
    });
    return res.end(out);
  }
  if (url.pathname === '/api/keys' && req.method === 'GET') return json({keys, long, standard, pressed: 0, ride: true, app: '', known: []});
  if (url.pathname === '/api/settings' && req.method === 'GET') return json(settings);
  if (url.pathname === '/api/wifi/scan') {
    return json({scanning: url.searchParams.has('start'), networks: url.searchParams.has('start') ? [] : [
      {ssid: 'Beispiel-WLAN', rssi: -58, open: false}, {ssid: '<b>Nachbar & "Co"</b>', rssi: -74, open: false},
      {ssid: 'Gast', rssi: -82, open: true}]});
  }
  if (url.pathname === '/api/wifi' && req.method === 'GET') return json(wifi);
  if (req.method === 'POST') {
    let body = '';
    req.on('data', d => body += d).on('end', () => {
      const f = Object.fromEntries(new URLSearchParams(body));
      if (url.pathname === '/api/training') {
        if (training) ended = {count: ended.count + 1, seconds: samples.length, distance: km * 1000, ok: true};
        training = f.on === '1';
        samples = []; km = m = climb = joules = 0; ride++;
      } else if (url.pathname === '/api/keys') {
        keys = f.keys.split(',').map(Number);
        long = f.long.split(',').map(Number);
      } else if (url.pathname === '/api/auto') {
        auto += f.up === '1' ? 2 : -2;
      } else if (url.pathname === '/api/settings') {
        settings = {gears: f.gears.split(',').map(Number), start: +f.start, hill: +f.hill, share: +f.share, ftp: +f.ftp, kg: +f.kg, vibrate: +f.vibrate, bc2: +f.bc2};
      } else if (url.pathname === '/api/reset') {
        return json({setup: 'Shiftling-514-Setup'});
      } else if (url.pathname === '/api/name') {
        wifi.name = f.name || 'Shiftling 514';
        wifi.host = wifi.name.toLowerCase().replace(/ /g, '-');
        return json({name: wifi.name, host: wifi.host});
      } else if (url.pathname === '/api/wifi') {
        wifi.state = 'trying';
        setTimeout(() => { wifi = {...wifi, ssid: f.ssid, state: f.password === 'falsch123' ? 'failed' : 'joined'}; }, 3000);
      }
      res.end('ok');
    });
    return;
  }
  res.statusCode = 404;
  res.end('not found');
}).listen(port, '127.0.0.1', () => console.log(`http://127.0.0.1:${port}`));
