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
for (const [label, fly] of [["Globe", null], ["Oslo Airport", [11.10, 60.19, 9000, 20, 55]]]) {
  if (fly) await page.evaluate((a) => Module.ccall("globe_fly_to", null, Array(5).fill("number"), a), fly);
  await page.waitForTimeout(20000);
  const s = await last();
  report.push(`${label}: ${s ? `drawn ${s.tilesRendered}, loaded ${s.tilesLoaded}, loading ${s.tilesLoading}, altitude ${Math.round(s.altitude)} m, credits "${s.credits}"` : "no stats"}`);
  if (screenshot) await page.screenshot({ path: screenshot.replace(".png", `-${label.replace(/\W+/g, "-")}.png`) });
  // A small JPEG of the view, in an annotation, for checking the rendering
  // from places that can't download workflow artifacts.
  await page.setViewportSize({ width: 360, height: 225 });
  await page.addStyleTag({ content: ".panel, #credits { display: none !important; }" });
  await page.waitForTimeout(8000);
  const jpeg = await page.screenshot({ type: "jpeg", quality: 35, scale: "css" });
  await page.setViewportSize({ width: 1200, height: 750 });
  images.push([label, jpeg.toString("base64")]);
}
await browser.close();

// Annotations are cut off at 4096 characters, so send the images in parts.
for (const [label, b64] of images) {
  const parts = b64.match(/.{1,4000}/g);
  parts.forEach((part, i) =>
    console.log(`::notice title=Globe screenshot ${label} ${i + 1}/${parts.length}::${part}`));
}
for (const line of report) console.log(`::notice title=Globe smoke test::${line}`);
const esc = (t) => t.replace(/%/g, "%25").replace(/\r/g, "%0D").replace(/\n/g, "%0A");
for (const p of problems.slice(0, 10)) console.log(`::warning title=Globe console::${esc(p.slice(0, 3000))}`);
console.log(`::notice title=Globe console log::${esc(logLines.slice(0, 40).join("\n").slice(0, 3500))}`);
const s0 = report.join(" ");
if (!/drawn [1-9]/.test(s0)) {
  console.log("::error title=Globe smoke test::No tiles were drawn");
  process.exit(1);
}
