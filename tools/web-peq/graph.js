"use strict";

const PeqGraph = (() => {
  const {preampDB, response} = PeqModel;

  function draw(canvas, headroomLabel, profile, enabled) {
    const width = canvas.clientWidth, height = canvas.clientHeight;
    if (!width || !height) return;
    const scale = devicePixelRatio;
    canvas.width = Math.round(width * scale);
    canvas.height = Math.round(height * scale);
    const ctx = canvas.getContext("2d");
    ctx.scale(scale, scale);
    const left = 29, right = width - 12, top = 9, bottom = height - 22;
    const x = hz => left + (right-left) * Math.log10(hz / 20) / 3;
    const y = db => (top+bottom)/2 - db * (bottom-top) / 24;
    const line = (x1, y1, x2, y2) => {
      ctx.beginPath();
      ctx.moveTo(x1, y1);
      ctx.lineTo(x2, y2);
      ctx.stroke();
    };
    ctx.font = "10px system-ui";
    ctx.fillStyle = "#a7bbc0";
    ctx.textAlign = "right";
    for (let db = -12; db <= 12; db += 3) {
      ctx.strokeStyle = db ? "#35464b" : "#60767b";
      line(left, y(db), right, y(db));
      ctx.fillText(db, left-6, y(db)+3);
    }
    ctx.textAlign = "center";
    for (const hz of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000]) {
      ctx.strokeStyle = "#35464b";
      line(x(hz), top, x(hz), bottom);
      ctx.fillText(hz < 1000 ? hz : `${hz/1000}k`, x(hz), bottom+13);
    }
    headroomLabel.classList.remove("warning");
    if (!profile) {
      headroomLabel.textContent = "Check filter settings";
      return;
    }
    const samples = response(profile, enabled), ceiling = -preampDB(profile);
    const clipping = samples.some(([, db]) => db > ceiling + 0.001);
    headroomLabel.textContent = clipping ? "Headroom exceeded · lower preamp" : "Dotted line shows headroom";
    headroomLabel.classList.toggle("warning", clipping);
    ctx.beginPath();
    ctx.rect(left, top, right-left, bottom-top);
    ctx.clip();
    ctx.strokeStyle = "#83e1c4";
    ctx.lineWidth = 1.7;
    ctx.beginPath();
    for (const [hz, db] of samples) ctx.lineTo(x(hz), y(db));
    ctx.stroke();
    const dotted = Math.min(bottom-1, Math.max(top+1, y(ceiling)));
    ctx.setLineDash([2, 4]);
    ctx.lineWidth = 1;
    ctx.strokeStyle = clipping ? "#ffad9b" : "#a7bbc0";
    line(left, dotted, right, dotted);
  }

  return {draw};
})();
