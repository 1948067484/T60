static const u8 zx279133_aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5,
	0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
	0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
	0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a,
	0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
	0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
	0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
	0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
	0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17,
	0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
	0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
	0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9,
	0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
	0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
	0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94,
	0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68,
	0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static inline u8 zx279133_aes_xtime(u8 x)
{
	return (x << 1) ^ ((x & 0x80) ? 0x1b : 0x00);
}

static void zx279133_aes128_encrypt_block(const u8 key[16], const u8 in[16],
					  u8 out[16])
{
	static const u8 rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
	};
	u8 rk[176];
	u8 state[16];
	unsigned int i, r, c;

	memcpy(rk, key, 16);
	for (i = 4; i < 44; i++) {
		u8 t[4];

		memcpy(t, &rk[(i - 1) * 4], 4);
		if ((i & 3) == 0) {
			u8 tmp = t[0];

			t[0] = zx279133_aes_sbox[t[1]] ^ rcon[(i / 4) - 1];
			t[1] = zx279133_aes_sbox[t[2]];
			t[2] = zx279133_aes_sbox[t[3]];
			t[3] = zx279133_aes_sbox[tmp];
		}
		rk[i * 4 + 0] = rk[(i - 4) * 4 + 0] ^ t[0];
		rk[i * 4 + 1] = rk[(i - 4) * 4 + 1] ^ t[1];
		rk[i * 4 + 2] = rk[(i - 4) * 4 + 2] ^ t[2];
		rk[i * 4 + 3] = rk[(i - 4) * 4 + 3] ^ t[3];
	}

	for (i = 0; i < 16; i++)
		state[i] = in[i] ^ rk[i];

	for (r = 1; r <= 10; r++) {
		u8 t;

		for (i = 0; i < 16; i++)
			state[i] = zx279133_aes_sbox[state[i]];

		t = state[1];
		state[1] = state[5];
		state[5] = state[9];
		state[9] = state[13];
		state[13] = t;

		t = state[2];
		state[2] = state[10];
		state[10] = t;
		t = state[6];
		state[6] = state[14];
		state[14] = t;

		t = state[15];
		state[15] = state[11];
		state[11] = state[7];
		state[7] = state[3];
		state[3] = t;

		if (r < 10) {
			for (c = 0; c < 4; c++) {
				u8 *col = &state[c * 4];
				u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				u8 tm = a0 ^ a1 ^ a2 ^ a3;

				col[0] ^= tm ^ zx279133_aes_xtime(a0 ^ a1);
				col[1] ^= tm ^ zx279133_aes_xtime(a1 ^ a2);
				col[2] ^= tm ^ zx279133_aes_xtime(a2 ^ a3);
				col[3] ^= tm ^ zx279133_aes_xtime(a3 ^ a0);
			}
		}

		for (i = 0; i < 16; i++)
			state[i] ^= rk[r * 16 + i];
	}

	memcpy(out, state, 16);
	memzero_explicit(rk, sizeof(rk));
	memzero_explicit(state, sizeof(state));
}

static void zx279133_aes_cmac_subkey(const u8 in[16], u8 out[16])
{
	u8 carry = 0;
	int i;

	for (i = 15; i >= 0; i--) {
		u8 next = (in[i] & 0x80) ? 1 : 0;

		out[i] = (in[i] << 1) | carry;
		carry = next;
	}
	if (in[0] & 0x80)
		out[15] ^= 0x87;
}

static void zx279133_pon_aes_cmac(const u8 key[16], const u8 *msg,
				  size_t len, u8 mac[16])
{
	u8 zero[16] = { 0 };
	u8 l[16], k1[16], k2[16];
	u8 x[16] = { 0 }, y[16], m_last[16];
	size_t n, i, j, rem;
	bool complete;

	zx279133_aes128_encrypt_block(key, zero, l);
	zx279133_aes_cmac_subkey(l, k1);
	zx279133_aes_cmac_subkey(k1, k2);

	n = (len + 15) / 16;
	if (n == 0) {
		n = 1;
		complete = false;
	} else {
		complete = (len % 16) == 0;
	}

	if (complete) {
		for (i = 0; i < 16; i++)
			m_last[i] = msg[(n - 1) * 16 + i] ^ k1[i];
	} else {
		rem = len % 16;
		memset(m_last, 0, 16);
		for (i = 0; i < rem; i++)
			m_last[i] = msg[(n - 1) * 16 + i];
		m_last[rem] = 0x80;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i < n - 1; i++) {
		for (j = 0; j < 16; j++)
			y[j] = x[j] ^ msg[i * 16 + j];
		zx279133_aes128_encrypt_block(key, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zx279133_aes128_encrypt_block(key, y, mac);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(x, sizeof(x));
	memzero_explicit(y, sizeof(y));
	memzero_explicit(m_last, sizeof(m_last));
}

static void zx279133_pon_calc_omci_mic_var(const u8 omci_ik[16], const u8 *pdu,
					   size_t pdu_len, u8 dir, u8 mic4[4])
{
	u8 zero[16] = { 0 };
	u8 l[16], k1[16], k2[16];
	u8 x[16] = { 0 }, y[16], m_last[16];
	size_t total_len = 1 + pdu_len;
	size_t n, i, j, rem;
	bool complete;

	zx279133_aes128_encrypt_block(omci_ik, zero, l);
	zx279133_aes_cmac_subkey(l, k1);
	zx279133_aes_cmac_subkey(k1, k2);

	n = (total_len + 15) / 16;
	complete = (total_len % 16) == 0;

	if (complete) {
		for (i = 0; i < 16; i++) {
			size_t idx = (n - 1) * 16 + i;
			u8 b = (idx == 0) ? dir : pdu[idx - 1];

			m_last[i] = b ^ k1[i];
		}
	} else {
		rem = total_len % 16;
		memset(m_last, 0, 16);
		for (i = 0; i < rem; i++) {
			size_t idx = (n - 1) * 16 + i;

			m_last[i] = (idx == 0) ? dir : pdu[idx - 1];
		}
		m_last[rem] = 0x80;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i < n - 1; i++) {
		for (j = 0; j < 16; j++) {
			size_t idx = i * 16 + j;
			u8 b = (idx == 0) ? dir : pdu[idx - 1];

			y[j] = x[j] ^ b;
		}
		zx279133_aes128_encrypt_block(omci_ik, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zx279133_aes128_encrypt_block(omci_ik, y, l);
	memcpy(mic4, l, 4);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(x, sizeof(x));
	memzero_explicit(y, sizeof(y));
	memzero_explicit(m_last, sizeof(m_last));
}
