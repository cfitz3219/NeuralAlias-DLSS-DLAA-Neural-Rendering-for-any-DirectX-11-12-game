// Two ribbons from the installer motion study, drawn in the original 1440 x 884 coordinates.
(() => {
  "use strict";
  const canvas = document.getElementById("waves");
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  const width = 1440, height = 884, period = 120000, tau = 2 * Math.PI;
  const reduced = matchMedia("(prefers-reduced-motion: reduce)");
  const ink = ctx.createLinearGradient(0, 0, width, 0);
  const stops = [[0,.68], [190,.95], [600,1], [905,.65], [1200,.37], [1440,.27]];
  for (const [x, alpha] of stops) ink.addColorStop(x / width, "rgba(255,179,124," + alpha + ")");

  function ribbon(count, base, minimum, rise, center, breadth, spread, phaseSpread, offset) {
    const samples = [];
    for (let x = 0; x <= width; x += 12) {
      const envelope = Math.exp(-.5 * ((x - center) / breadth) ** 2);
      samples.push({x, envelope, amplitude: minimum + rise * envelope, angle: tau * (x - 116 - offset) / 1320});
    }
    return {count, base, spread, phaseSpread, samples};
  }
  const upper = ribbon(13, 387, 48, 197, 560, 275, 42, .29, 0);
  const lower = ribbon(9, 651, 30, 75, 608, 320, 37, .19, 112);
  let elapsed = 0, started = null, lastPaint = -Infinity, request = 0;

  function paint(time) {
    ctx.setTransform(canvas.width / width, 0, 0, canvas.height / height, 0, 0);
    ctx.clearRect(0, 0, width, height);
    ctx.strokeStyle = ink;
    ctx.lineJoin = "round";
    const phase = tau * ((time % period) / period);
    const breath = .91 + .09 * Math.cos(phase - .75);
    for (const band of [upper, lower]) {
      ctx.lineWidth = band === upper ? 1.65 : 1.5;
      ctx.globalAlpha = band === upper ? 1 : .86;
      ctx.beginPath();
      for (let i = 0; i < band.count; ++i) {
        const lane = i / (band.count - 1) - .5;
        for (const s of band.samples) {
          const a = s.angle - phase + lane * band.phaseSpread;
          const wave = (Math.cos(a) + .15 * Math.cos(2*a) + .045 * Math.cos(3*a)) / 1.195;
          const separation = band.spread * (1 + .32 * s.envelope * Math.max(0, wave));
          const lift = (1 - Math.cos(phase)) * .5 * s.envelope * (band === upper ? 15 : 9);
          const y = band.base + lane * separation - s.amplitude * breath * wave - lift;
          if (s.x === 0) ctx.moveTo(s.x, y);
          else ctx.lineTo(s.x, y);
        }
      }
      ctx.stroke();
    }
  }
  function tick(now) {
    if (now - lastPaint >= 1000 / 30 - 1) {
      paint(elapsed + now - started);
      lastPaint = now;
    }
    request = requestAnimationFrame(tick);
  }
  function updatePlayback() {
    const now = performance.now();
    if (started !== null) elapsed += now - started;
    started = null;
    cancelAnimationFrame(request);
    if (document.hidden) return;
    paint(elapsed);
    if (!reduced.matches) {
      started = now;
      request = requestAnimationFrame(tick);
    }
  }
  new ResizeObserver(() => {
    const scale = Math.min(devicePixelRatio, 2);
    canvas.width = Math.max(1, Math.round(canvas.clientWidth * scale));
    canvas.height = Math.max(1, Math.round(canvas.clientHeight * scale));
    updatePlayback();
  }).observe(canvas);
  document.addEventListener("visibilitychange", updatePlayback);
  reduced.addEventListener("change", updatePlayback);
})();
