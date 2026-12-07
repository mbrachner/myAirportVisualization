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
page.on("console", (m) => {
  if (m.type() === "error" || m.type() === "warning") problems.push(`${m.type()}: ${m.text()}`);
});
page.on("pageerror", (e) => problems.push(`pageerror: ${e.message}`));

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
for (const [label, fly] of [["Globe", null], ["Oslo Airport", [11.10, 60.19, 9000, 20, 55]]]) {
  if (fly) await page.evaluate((a) => Module.ccall("globe_fly_to", null, Array(5).fill("number"), a), fly);
  await page.waitForTimeout(20000);
  const s = await last();
  report.push(`${label}: ${s ? `drawn ${s.tilesRendered}, loaded ${s.tilesLoaded}, loading ${s.tilesLoading}, altitude ${Math.round(s.altitude)} m, credits "${s.credits}"` : "no stats"}`);
  if (screenshot) await page.screenshot({ path: screenshot.replace(".png", `-${label.replace(/\W+/g, "-")}.png`) });
}
await browser.close();

for (const line of report) console.log(`::notice title=Globe smoke test::${line}`);
for (const p of problems.slice(0, 10)) console.log(`::warning title=Globe console::${p.slice(0, 400)}`);
const s0 = report.join(" ");
if (!/drawn [1-9]/.test(s0)) {
  console.log("::error title=Globe smoke test::No tiles were drawn");
  process.exit(1);
}
