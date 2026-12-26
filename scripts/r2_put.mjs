#!/usr/bin/env node
// Upload a file to a cfbox signed R2 URL (single PUT up to one part).
import fs from "node:fs";
import { pathToFileURL } from "node:url";

const PART = 32 * 1024 * 1024;

function readChunk(io, fd, offset, len) {
  const buf = Buffer.allocUnsafe(len);
  let pos = 0;
  while (pos < len) {
    const n = io.readSync(fd, buf, pos, len - pos, offset + pos);
    if (n === 0) throw new Error(`Unexpected EOF at byte ${offset + pos}`);
    pos += n;
  }
  return buf;
}

async function req(method, target, body, headers = {}) {
  for (let i = 1; ; i++) {
    try {
      const r = await fetch(target, { method, body, headers });
      if (r.ok) return r;
      const txt = await r.text();
      if (i >= 4) throw new Error(`${method} ${r.status}: ${txt}`);
    } catch (e) {
      if (i >= 4) throw e;
    }
    await new Promise((ok) => setTimeout(ok, 1000 * i));
  }
}

export async function upload(file, url, { io = fs, request = req, partSize = PART } = {}) {
  const fd = io.openSync(file, "r");
  try {
    const { size } = io.fstatSync(fd);
    const chunk = (offset, len) => readChunk(io, fd, offset, len);
    if (size <= partSize) {
      const response = await request("PUT", url, chunk(0, size));
      return { size, message: await response.text() };
    }
    const sep = url.includes("?") ? "&" : "?";
    const { uploadId } = await (await request("POST", `${url}${sep}mpu=create`)).json();
    const target = `${url}${sep}mpu=${encodeURIComponent(uploadId)}`;
    const total = Math.ceil(size / partSize);
    const done = [];
    let next = 0, failure;
    async function worker() {
      try {
        while (!failure && next < total) {
          const idx = next++;
          const offset = idx * partSize;
          const len = Math.min(partSize, size - offset);
          const r = await request("PUT", `${target}&part=${idx + 1}`, chunk(offset, len));
          done.push(await r.json());
        }
      } catch (error) {
        failure ??= error || new Error("Multipart upload failed");
      }
    }
    // Stop issuing parts on the first error and drain every pending request
    // before closing the descriptor. cfbox exposes no documented abort here.
    await Promise.all(Array.from({ length: Math.min(4, total) }, worker));
    if (failure) throw failure;
    done.sort((a, b) => a.partNumber - b.partNumber);
    const fin = await request("POST", `${target}&complete`, JSON.stringify(done),
                              { "content-type": "application/json" });
    return { size, message: await fin.text() };
  } finally {
    io.closeSync(fd);
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const [file, url] = process.argv.slice(2);
  if (!file || !url) {
    console.error("Usage: node r2_put.mjs <file> <signed-url>");
    process.exit(2);
  }
  const t0 = Date.now();
  const { size, message } = await upload(file, url);
  console.log(`Uploaded ${(size / 1048576).toFixed(1)} MiB in ${((Date.now() - t0) / 1000).toFixed(1)}s: ${message}`);
}
