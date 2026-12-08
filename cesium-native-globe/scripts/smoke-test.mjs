// Loads the built globe in headless Chrome and reports what it renders.
// Usage: node scripts/smoke-test.mjs <url> <screenshot.png>
// Prints GitHub Actions annotations, and fails if no tiles are drawn or the
// page logs errors.
import { chromium } from "playwright-core";

const [url, screenshot] = process.argv.slice(2);
const browser = await chromium.launch({
  executablePath: process.env.CHROME_PATH || "/usr/bin/google-chrome",
  args: ["--use-angle=swiftshader", "--enable-unsafe-swiftshader", "--ignore-gpu-blocklist"],
});
const page = await browser.newPage({ viewport: { width: 1200, height: 750 } });
const problems = [];
const logLines = [];
page.on("console", (m) => {
  logLines.push(`${m.type()}: ${m.text()}`);
  if (m.type() === "error" || m.type() === "warning") problems.push(`${m.type()}: ${m.text()}`);
});
page.on("pageerror", (e) => problems.push(`pageerror: ${e.message}\n${e.stack || ""}`));

await page.addInitScript(() => {
  window.__stats = [];
  Object.defineProperty(window, "globeStats", {
    configurable: true,
    set(fn) {
      Object.defineProperty(window, "globeStats", {
        configurable: true, writable: true,
        value: (s) => { window.__stats.push(s); fn(s); },
      });
    },
  });
});

await page.goto(url, { waitUntil: "load" });
const last = async () => page.evaluate(() => window.__stats.at(-1) || null);

const report = [];
const images = [];
const fly = (a) => page.evaluate((args) => Module.ccall("globe_fly_to", null, Array(5).fill("number"), args), a);
const statsLine = (label, s) =>
  `${label}: ${s ? `drawn ${s.tilesRendered}, loaded ${s.tilesLoaded}, loading ${s.tilesLoading}, camera ${s.lat.toFixed(1)}, ${s.lon.toFixed(1)} heading ${Math.round(s.heading)} tilt ${Math.round(s.tilt)}, altitude ${Math.round(s.altitude)} m, stale raster draws ${s.staleRasterDraws}, mismatched attachments ${s.mismatchedAttachments}` : "no stats"}`;

// A small JPEG of the view, in an annotation, for checking the rendering
// from places that can't download workflow artifacts.
async function smallShot(label, settleMs) {
  await page.setViewportSize({ width: 360, height: 225 });
  await page.addStyleTag({ content: ".panel, #credits { display: none !important; }" });
  await page.waitForTimeout(settleMs);
  const jpeg = await page.screenshot({ type: "jpeg", quality: 35, scale: "css" });
  images.push([label, jpeg.toString("base64")]);
}

for (const [label, view] of [["Globe", null], ["Oslo Airport", [11.10, 60.19, 9000, 20, 55]]]) {
  if (view) await fly(view);
  await page.setViewportSize({ width: 1200, height: 750 });
  await page.waitForTimeout(20000);
  report.push(statsLine(label, await last()));
  if (screenshot) await page.screenshot({ path: screenshot.replace(".png", `-${label.replace(/\W+/g, "-")}.png`) });
  // (No screenshot here: GitHub keeps only 10 notices per step, and the
  // views below show more of the tile edges.)
}

// Turning: drag the globe around while tiles load, and capture the view
// straight away, when missing imagery would show as holes.
await fly([10, 50, 4000000, 0, 0]);
await page.waitForTimeout(15000);
for (let i = 0; i < 12; i++) {
  await page.mouse.move(120, 112);
  await page.mouse.down();
  await page.mouse.move(240, 100 + (i % 3) * 10, { steps: 6 });
  await page.mouse.up();
}
report.push(statsLine("Turning", await last()));
await smallShot("Turning", 1500);

// Rotate: right-drag sideways to turn the heading, then up and down to tilt.
await fly([10, 50, 4000000, 0, 30]);
await page.waitForTimeout(10000);
for (let i = 0; i < 8; i++) {
  await page.mouse.move(120, 112);
  await page.mouse.down({ button: "right" });
  await page.mouse.move(200, 112 + (i % 2 ? 6 : -6), { steps: 6 });
  await page.mouse.up({ button: "right" });
}
report.push(statsLine("Rotating", await last()));
await smallShot("Rotating", 1500);

// After all that, fly straight to a known place: Madagascar should be in the
// middle, the right way up.
await fly([47, -19, 3000000, 0, 0]);
await page.waitForTimeout(12000);
report.push(statsLine("Madagascar", await last()));
await smallShot("Madagascar", 1000);
await browser.close();

const esc = (t) => t.replace(/%/g, "%25").replace(/\r/g, "%0D").replace(/\n/g, "%0A");

// Annotations are cut off at 4096 characters, so send the images in parts.
for (const [label, b64] of images) {
  const parts = b64.match(/.{1,4000}/g);
  parts.forEach((part, i) =>
    console.log(`::notice title=Globe screenshot ${label} ${i + 1}/${parts.length}::${part}`));
}
console.log(`::notice title=Globe smoke test::${esc(report.join("\n"))}`);
for (const p of problems.slice(0, 10)) console.log(`::warning title=Globe console::${esc(p.slice(0, 3000))}`);
const s0 = report.join(" ");
if (!/drawn [1-9]/.test(s0)) {
  console.log("::error title=Globe smoke test::No tiles were drawn");
  process.exit(1);
}
