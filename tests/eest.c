// Exercise the adapter's private helpers without exposing them through evm.h.
#define main eest_cli_main
#include "../src/eest.c"
#undef main
#include <assert.h>

static void encodings(Arena *a) {
  Bytes out, src = integer(a, 1);
  assert(item(&src, &out, false) && !src.n && out.n == 1 && *out.p == 1);
  src = decode(a, "8101");
  assert(!item(&src, &out, false));
  src = decode(a, "81");
  assert(!item(&src, &out, false));
  src = decode(a, "8180");
  assert(item(&src, &out, false) && !src.n && out.n == 1 && *out.p == 128);
}
static void typed_fields(Arena *a) {
  const char json[] =
      "{\"nonce\":0,\"to\":273,\"gasPrice\":4,\"maxFeePerGas\":4,"
      "\"maxPriorityFeePerGas\":3,\"maxFeePerBlobGas\":5,"
      "\"accessList\":[{\"address\":17,\"storageKeys\":[33]}],"
      "\"blobVersionedHashes\":[66],\"authorizationList\":[{"
      "\"chainId\":1,\"address\":18,\"nonce\":2,\"v\":1,\"r\":3,\"s\":4}]}";
  yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
  assert(doc);
  J *tx = yyjson_doc_get_root(doc), *list = get(tx, "accessList");
  Bytes data = decode(a, "02");
  for (int type = 1; type <= 4; type++) {
    Bytes parts[] = {
        decode(a, type == 1 ? "018004" : "01800304"),
        decode(a, "8275309400000000000000000000000000000000000001110102"
                  "f838f7940000000000000000000000000000000000000011"
                  "e1a00000000000000000000000000000000000000000000000000000000000000021"),
        {0}};
    if (type == 3)
      parts[2] = decode(a, "05e1a00000000000000000000000000000000000000000000000000000000000000042");
    if (type == 4)
      parts[2] = decode(a, "dbda0194000000000000000000000000000000000000001202010304");
    Bytes all = concat(a, parts, 3), fields = all;
    assert(signed_fields(&fields, tx, type, 1, list, 30000, 1, data, false));
    assert(!fields.n);
    // Change a storage key, blob hash or authorization signature component.
    all.p[all.n - 1] ^= 1;
    assert(!signed_fields(&all, tx, type, 1, list, 30000, 1, data, false));
  }
  yyjson_doc_free(doc);
}
static void fees(void) {
  // Independent integer series vectors. At 590000000 the sum needs 277 bits.
  assert(blobfee(Cancun, 0) == 1);
  assert(blobfee(Cancun, 503316479) ==
         hex("2d619cd6347b87d7bfbcf51794d50ae45811816269e485cb79fefe1"));
  assert(blobfee(Cancun, 503316480) ==
         hex("2d619dba44ebcb343bf695df26f08abe5e34b9fb37a6ec8d48d3732"));
  assert(blobfee(Cancun, 503316481) ==
         hex("2d619e9e557af18f8a981fbc2345e830b74cc635ddd263bf8f9907b"));
  assert(blobfee(Cancun, 590000000) ==
         hex("7ccf51fb856d2e9b583e4571c0a05467152335eefde3b2ecefce4cc46bbb720d"));
  assert(blobfee(Cancun, 600000000) == ~(U)0);
  assert(blobfee(Prague, ~(U)0) == ~(U)0);
}
static void word(U x) {
  B buf[32];
  store(buf, x);
  printhex(SPAN(buf, 32));
  putchar('\n');
}
int main(void) {
  World w = {.fork = Prague};
  encodings(&w.arena);
  typed_fields(&w.arena);
  fees();
  assert(visit("missing", NULL, FTW_NS) != 0);
  assert(visit("unreadable", NULL, FTW_DNR) != 0);
  // One-wei transfer with zero gas price. Recover the sender from fixed
  // public test bytes and construct the expected state without running a VM.
  Bytes tx = decode(&w.arena, "df808082753094000000000000000000000000000000000000011101801b0101");
  printhex(tx);
  putchar('\n');
  tx.p[0] = 0xdc;
  B hash[32];
  store(hash, keccak(tx.p, tx.n - 3));
  U sender = recover(hash, 0, 1, 1);
  assert(sender && sender != 0x111);
  word(sender);
  Account *from = account(&w, sender), *to = account(&w, 0x111);
  from->exists = to->exists = true;
  from->nonce = to->balance = 1;
  word(state_root(&w));
  word(keccak("\xc0", 1));
  clear(&w.arena);
}
