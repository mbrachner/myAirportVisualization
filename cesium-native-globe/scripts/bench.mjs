// Runs web/bench.html (Cesium Native wasm vs CesiumJS) in headless Chrome and
// prints the results as GitHub Actions annotations.
// Usage: node scripts/bench.mjs <url of bench.html> [rounds]
import { chromium } from "playwright-core";

const [url, rounds = "2"] = process.argv.slice(2);
const esc = (t) => t.replace(/%/g, "%25").replace(/\r/g, "%0D").replace(/\n/g, "%0A");
const browser = await chromium.launch({
  executablePath: process.env.CHROME_PATH || "/usr/bin/google-chrome",
  args: ["--use-angle=swiftshader", "--enable-unsafe-swiftshader", "--ignore-gpu-blocklist",
    "--enable-precise-memory-info"],
});
const page = await browser.newPage({ viewport: { width: 1320, height: 1100 } });
const problems = [];
page.on("pageerror", (e) => problems.push(`pageerror: ${e.message}`));
page.on("console", (m) => { if (m.type() === "error") problems.push(m.text()); });
await page.goto(`${url}?auto&rounds=${rounds}`);
await page.waitForFunction(() => window.benchResults, null, { timeout: 40 * 60 * 1000, polling: 2000 });
const results = await page.evaluate(() => window.benchResults);
const cpu = (await import("node:os")).cpus();
const lines = [`Headless Chrome, SwiftShader (software WebGL), ${cpu.length}x ${cpu[0]?.model}, ${rounds} rounds`, ""];
const engines = results.runs.slice(0, 2).map((r) => r.version || r.engine);
lines.push(`metric | ${engines.join(" | ")}`);
for (const row of results.summary) {
  lines.push(`${row.label} | ${row.values.map((v) => (v == null ? "-" : v.toFixed(row.digits))).join(" | ")}`);
}
console.log(`::notice title=Globe benchmark::${esc(lines.join("\n"))}`);
console.log(`::notice title=Globe benchmark runs::${esc(JSON.stringify(results.runs).slice(0, 4000))}`);
for (const p of problems.slice(0, 5)) console.log(`::warning title=Benchmark page::${esc(p.slice(0, 2000))}`);
await browser.close();
