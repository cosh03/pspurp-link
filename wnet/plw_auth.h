/* plw_auth.h: WiFi link handshake (WIFI.md "Security"), shared by pspurp_wnet.prx and usbhostfs_pc -W.
 * HMAC-SHA256 challenge-response with a per-PSP 32-byte key (PC: <app data>/wifi-keys/<card>.key, PSP:
 * PSPURPLINK/wifi.key, both 64 hex chars, written by the PSPURP app at sync).
 *   PSP   -> relay: "PLW2" u32 flags, char card[16], u8 cn[16]
 *   relay -> PSP  : "PLWS" u8 sn[16], u8 mac[32] = HMAC(K, "PLW2 relay" cn sn card)   ("PLWK" alone: no key for the card)
 *   PSP   -> relay: u8 mac[32] = HMAC(K, "PLW2 psp" sn cn card)
 * Both sides check the other's MAC (constant time); any mismatch closes the socket before a frame is moved. */
#ifndef PLW_AUTH_H
#define PLW_AUTH_H
#include <stdint.h>
#include <string.h>

typedef struct { uint32_t h[8]; uint64_t n; uint8_t b[64]; unsigned bl; } plw_sha;

static const uint32_t plw_k[64] = {
	0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
	0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
	0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
	0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
	0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
	0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define PLW_ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static __attribute__((unused)) void plw_sha_blk(plw_sha *s, const uint8_t *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, h;
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | p[4*i+1] << 16 | p[4*i+2] << 8 | p[4*i+3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = PLW_ROR(w[i-15], 7) ^ PLW_ROR(w[i-15], 18) ^ w[i-15] >> 3, s1 = PLW_ROR(w[i-2], 17) ^ PLW_ROR(w[i-2], 19) ^ w[i-2] >> 10;
		w[i] = w[i-16] + s0 + w[i-7] + s1;
	}
	a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (PLW_ROR(e, 6) ^ PLW_ROR(e, 11) ^ PLW_ROR(e, 25)) + ((e & f) ^ (~e & g)) + plw_k[i] + w[i];
		uint32_t t2 = (PLW_ROR(a, 2) ^ PLW_ROR(a, 13) ^ PLW_ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static __attribute__((unused)) void plw_sha_init(plw_sha *s)
{
	static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
	memcpy(s->h, iv, sizeof iv); s->n = 0; s->bl = 0;
}

static __attribute__((unused)) void plw_sha_add(plw_sha *s, const void *d, unsigned n)
{
	const uint8_t *p = d;
	s->n += n;
	while (n--) { s->b[s->bl++] = *p++; if (s->bl == 64) { plw_sha_blk(s, s->b); s->bl = 0; } }
}

static __attribute__((unused)) void plw_sha_end(plw_sha *s, uint8_t out[32])
{
	uint64_t bits = s->n * 8; uint8_t z = 0x80;
	plw_sha_add(s, &z, 1); z = 0;
	while (s->bl != 56) plw_sha_add(s, &z, 1);
	uint8_t L[8]; for (int i = 0; i < 8; i++) L[i] = bits >> (56 - 8 * i);
	plw_sha_add(s, L, 8);
	for (int i = 0; i < 8; i++) { out[4*i] = s->h[i] >> 24; out[4*i+1] = s->h[i] >> 16; out[4*i+2] = s->h[i] >> 8; out[4*i+3] = s->h[i]; }
}

/* HMAC-SHA256(key[32], label, a[16], b[16], card[16]) */
static __attribute__((unused)) void plw_mac(const uint8_t key[32], const char *label, const uint8_t *a, const uint8_t *b, const char *card, uint8_t out[32])
{
	uint8_t k[64], ih[32]; plw_sha s;
	memset(k, 0, 64); memcpy(k, key, 32);
	for (int i = 0; i < 64; i++) k[i] ^= 0x36;
	plw_sha_init(&s); plw_sha_add(&s, k, 64); plw_sha_add(&s, label, strlen(label));
	plw_sha_add(&s, a, 16); plw_sha_add(&s, b, 16); plw_sha_add(&s, card, 16); plw_sha_end(&s, ih);
	for (int i = 0; i < 64; i++) k[i] ^= 0x36 ^ 0x5c;
	plw_sha_init(&s); plw_sha_add(&s, k, 64); plw_sha_add(&s, ih, 32); plw_sha_end(&s, out);
	memset(k, 0, sizeof k);
}

static __attribute__((unused)) int plw_eq(const uint8_t *a, const uint8_t *b, int n)
{
	uint8_t d = 0;
	for (int i = 0; i < n; i++) d |= a[i] ^ b[i];
	return d == 0;
}

/* 64 hex chars (whitespace after is fine) -> key[32]; 0 ok, -1 malformed */
static __attribute__((unused)) int plw_parse_key(const char *t, uint8_t key[32])
{
	for (int i = 0; i < 64; i++) {
		char c = t[i]; int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (v < 0) return -1;
		if (i & 1) key[i / 2] |= v; else key[i / 2] = v << 4;
	}
	char e = t[64];
	return e == 0 || e == '\n' || e == '\r' || e == ' ' ? 0 : -1;
}
#endif
