/**
 * Generates every Windows/MSIX icon asset from the single source logo.
 *
 * Source of truth: Assets/gbeam.svg
 * Never hand-edit the generated PNGs — change the SVG and re-run this.
 *
 *   npm install
 *   node generate_icons.js
 */

const fs = require("fs");
const path = require("path");
const sharp = require("sharp");

const ROOT = __dirname;
const SOURCE_SVG = path.join(ROOT, "Assets", "gbeam.svg");
const OUT_DIR = path.join(ROOT, "GBeam.Windows", "Assets");
const ICO_PATH = path.join(OUT_DIR, "gbeam.ico");

/** Fraction of the tile the mark occupies. The rest is breathing room. */
const CONTENT_SCALE = 0.78;

/** Same ratio for small target sizes, where the mark needs more of the box. */
const CONTENT_SCALE_SMALL = 0.9;

/** MSIX scale factors Windows ships assets for. */
const SCALES = [100, 125, 150, 200, 400];

/** Unplated sizes used for the taskbar, Start list and Alt-Tab. */
const TARGET_SIZES = [16, 24, 32, 48, 256];

const ICO_SIZES = [16, 24, 32, 48, 64, 128, 256];

// ---------------------------------------------------------------- source

const rawSvg = fs.readFileSync(SOURCE_SVG, "utf8");

const viewBoxMatch = rawSvg.match(/viewBox="([\d.\-\s]+)"/);
if (!viewBoxMatch) throw new Error("Source SVG has no viewBox");
const [vbX, vbY, vbW, vbH] = viewBoxMatch[1].trim().split(/\s+/).map(Number);

const innerSvg = rawSvg
  .replace(/^[\s\S]*?<svg[^>]*>/, "")
  .replace(/<\/svg>\s*$/, "");

/**
 * Re-frames the artwork on a square canvas so every output is centred with
 * consistent margin. The source viewBox is neither square nor centred on the
 * origin, so it cannot be scaled directly.
 */
function squareSvg(contentScale, monochrome) {
  const side = Math.max(vbW, vbH) / contentScale;
  const cx = vbX + vbW / 2;
  const cy = vbY + vbH / 2;
  const minX = cx - side / 2;
  const minY = cy - side / 2;

  const body = monochrome
    ? innerSvg.replace(/fill:#[0-9A-Fa-f]{3,6}/g, "fill:#FFFFFF")
    : innerSvg;

  return Buffer.from(
    `<svg xmlns="http://www.w3.org/2000/svg" viewBox="${minX} ${minY} ${side} ${side}">${body}</svg>`
  );
}

async function render(size, file, { small = false, monochrome = false } = {}) {
  const svg = squareSvg(small ? CONTENT_SCALE_SMALL : CONTENT_SCALE, monochrome);
  await sharp(svg, { density: 900 })
    .resize(size, size, { fit: "contain", background: { r: 0, g: 0, b: 0, alpha: 0 } })
    .png({ compressionLevel: 9 })
    .toFile(path.join(OUT_DIR, file));
  return file;
}

/** Wide and splash assets sit on a transparent canvas wider than the mark. */
async function renderCanvas(width, height, file) {
  const markSize = Math.round(Math.min(width, height) * 0.72);
  const mark = await sharp(squareSvg(CONTENT_SCALE_SMALL, false), { density: 900 })
    .resize(markSize, markSize)
    .png()
    .toBuffer();

  await sharp({
    create: {
      width,
      height,
      channels: 4,
      background: { r: 0, g: 0, b: 0, alpha: 0 },
    },
  })
    .composite([{ input: mark, gravity: "center" }])
    .png({ compressionLevel: 9 })
    .toFile(path.join(OUT_DIR, file));
  return file;
}

/**
 * Builds a multi-size .ico. Each entry is a complete PNG, which Windows Vista
 * and later accept, so no BMP/AND-mask encoding is needed.
 */
async function buildIco() {
  const images = [];
  for (const size of ICO_SIZES) {
    const buffer = await sharp(squareSvg(size <= 32 ? CONTENT_SCALE_SMALL : CONTENT_SCALE, false), {
      density: 900,
    })
      .resize(size, size)
      .png({ compressionLevel: 9 })
      .toBuffer();
    images.push({ size, buffer });
  }

  const header = Buffer.alloc(6);
  header.writeUInt16LE(0, 0); // reserved
  header.writeUInt16LE(1, 2); // type: icon
  header.writeUInt16LE(images.length, 4);

  const directory = Buffer.alloc(16 * images.length);
  let offset = header.length + directory.length;

  images.forEach((image, i) => {
    const at = i * 16;
    // 256 is stored as 0 in the single width/height bytes.
    directory.writeUInt8(image.size === 256 ? 0 : image.size, at + 0);
    directory.writeUInt8(image.size === 256 ? 0 : image.size, at + 1);
    directory.writeUInt8(0, at + 2); // palette size
    directory.writeUInt8(0, at + 3); // reserved
    directory.writeUInt16LE(1, at + 4); // colour planes
    directory.writeUInt16LE(32, at + 6); // bits per pixel
    directory.writeUInt32LE(image.buffer.length, at + 8);
    directory.writeUInt32LE(offset, at + 12);
    offset += image.buffer.length;
  });

  fs.writeFileSync(
    ICO_PATH,
    Buffer.concat([header, directory, ...images.map((i) => i.buffer)])
  );
  return path.basename(ICO_PATH);
}

// ---------------------------------------------------------------- run

(async () => {
  fs.mkdirSync(OUT_DIR, { recursive: true });

  const written = [];

  // Tiles and store assets, at every scale factor.
  const tiles = [
    ["Square44x44Logo", 44],
    ["Square71x71Logo", 71],
    ["Square150x150Logo", 150],
    ["Square310x310Logo", 310],
    ["StoreLogo", 50],
    ["LockScreenLogo", 24],
  ];

  for (const [name, base] of tiles) {
    written.push(await render(base, `${name}.png`));
    for (const scale of SCALES) {
      const size = Math.round((base * scale) / 100);
      written.push(await render(size, `${name}.scale-${scale}.png`, { small: base <= 44 }));
    }
  }

  // Unplated variants are what the taskbar and Start list actually draw.
  for (const size of TARGET_SIZES) {
    written.push(await render(size, `Square44x44Logo.targetsize-${size}.png`, { small: true }));
    written.push(
      await render(size, `Square44x44Logo.targetsize-${size}_altform-unplated.png`, { small: true })
    );
  }

  // The badge is drawn as a white silhouette by the shell.
  written.push(await render(24, "BadgeLogo.png", { small: true, monochrome: true }));
  for (const scale of SCALES) {
    written.push(
      await render(Math.round((24 * scale) / 100), `BadgeLogo.scale-${scale}.png`, {
        small: true,
        monochrome: true,
      })
    );
  }

  // Wide tile and splash keep the mark centred on a transparent canvas.
  written.push(await renderCanvas(310, 150, "Wide310x150Logo.png"));
  for (const scale of SCALES) {
    written.push(
      await renderCanvas(
        Math.round((310 * scale) / 100),
        Math.round((150 * scale) / 100),
        `Wide310x150Logo.scale-${scale}.png`
      )
    );
  }

  written.push(await renderCanvas(620, 300, "SplashScreen.png"));
  for (const scale of SCALES) {
    written.push(
      await renderCanvas(
        Math.round((620 * scale) / 100),
        Math.round((300 * scale) / 100),
        `SplashScreen.scale-${scale}.png`
      )
    );
  }

  // SmallTile is the manifest name for the 71x71 tile.
  fs.copyFileSync(path.join(OUT_DIR, "Square71x71Logo.png"), path.join(OUT_DIR, "SmallTile.png"));
  written.push("SmallTile.png");

  written.push(await buildIco());

  // The trailer shows the same mark, so it is generated here too.
  const trailerIcon = path.join(ROOT, "trailer", "public", "shots", "icon.png");
  if (fs.existsSync(path.dirname(trailerIcon))) {
    await sharp(squareSvg(CONTENT_SCALE, false), { density: 900 })
      .resize(1024, 1024)
      .png({ compressionLevel: 9 })
      .toFile(trailerIcon);
    written.push("trailer/public/shots/icon.png");
  }

  console.log(`Generated ${written.length} files into ${path.relative(ROOT, OUT_DIR)}`);
})().catch((error) => {
  console.error(error);
  process.exit(1);
});
