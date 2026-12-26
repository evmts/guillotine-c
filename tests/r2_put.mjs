import assert from "node:assert/strict";
import { upload } from "../scripts/r2_put.mjs";

function mock(size, available, fail = false) {
  const events = [];
  const io = {
    openSync() { return 12; },
    fstatSync(fd) {
      assert.equal(fd, 12);
      return { size };
    },
    readSync(fd, buf, offset, len, pos) {
      assert.equal(fd, 12);
      assert(!events.includes("close"));
      if (pos >= available) return 0;
      buf[offset] = pos;
      return 1; // Short reads that make progress are valid.
    },
    closeSync() { events.push("close"); },
  };
  async function request(method, url, body) {
    if (url.endsWith("mpu=create"))
      return { json: () => ({ uploadId: "test" }) };
    if (url.endsWith("&complete")) {
      events.push(JSON.parse(body).map(x => x.partNumber));
      return { text: () => "done" };
    }
    assert.equal(method, "PUT");
    const partNumber = Number(url.split("part=")[1] || 1);
    events.push(partNumber);
    if (fail && partNumber === 2) throw new Error("part failure");
    await new Promise(resolve => setImmediate(resolve));
    events.push("finished " + partNumber);
    return { json: () => ({ partNumber }), text: () => "done" };
  }
  return { events, result: upload("file", "mock", { io, request, partSize: 4 }) };
}

for (const size of [4, 10]) {
  const { events, result } = mock(size, size - 1);
  await assert.rejects(result, /Unexpected EOF/);
  assert.deepEqual(events, size === 4 ? ["close"] :
    [1, 2, "finished 1", "finished 2", "close"]);
}
{
  const { events, result } = mock(32, 32, true);
  await assert.rejects(result, /part failure/);
  assert.deepEqual(events, [1, 2, 3, 4, "finished 1", "finished 3", "finished 4", "close"]);
}
for (const size of [4, 10]) {
  const { events, result } = mock(size, size);
  assert.deepEqual(await result, { size, message: "done" });
  assert.equal(events.at(-1), "close");
  if (size === 10) assert.deepEqual(events.at(-2), [1, 2, 3]);
}
