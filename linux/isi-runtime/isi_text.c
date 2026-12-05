// SPDX-License-Identifier: GPL-2.0-only
/* 3GPP 23.038 text conversions for USSD and SMS */
#include <string.h>
#include "isi_text.h"

static const uint16_t gsm7[128] = {
	64, 163, 36, 165, 232, 233, 249, 236, 242, 199, 10, 216, 248, 13, 197, 229,
	916, 95, 934, 915, 923, 937, 928, 936, 931, 920, 926, 0x1b, 198, 230, 223, 201,
	32, 33, 34, 35, 164, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
	48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63,
	161, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
	80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 196, 214, 209, 220, 167,
	191, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111,
	112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 228, 246, 241, 252, 224
};

static const struct {
	uint8_t septet;
	uint16_t value;
} extension[] = {
	{0x0a, 12}, {0x14, '^'}, {0x28, '{'}, {0x29, '}'}, {0x2f, '\\'},
	{0x3c, '['}, {0x3d, '~'}, {0x3e, ']'}, {0x40, '|'}, {0x65, 0x20ac}
};

size_t utf8_put(char *out, size_t capacity, size_t at, unsigned value)
{
	size_t need = value < 0x80 ? 1 : value < 0x800 ? 2 : value < 0x10000 ? 3 : 4;

	if (at + need >= capacity)
		return at;
	if (need == 1) {
		out[at++] = value;
	} else if (need == 2) {
		out[at++] = 0xc0 | value >> 6;
		out[at++] = 0x80 | (value & 0x3f);
	} else if (need == 3) {
		out[at++] = 0xe0 | value >> 12;
		out[at++] = 0x80 | (value >> 6 & 0x3f);
		out[at++] = 0x80 | (value & 0x3f);
	} else {
		out[at++] = 0xf0 | value >> 18;
		out[at++] = 0x80 | (value >> 12 & 0x3f);
		out[at++] = 0x80 | (value >> 6 & 0x3f);
		out[at++] = 0x80 | (value & 0x3f);
	}
	out[at] = 0;
	return at;
}

static long next_utf8(const char **text)
{
	const uint8_t *p = (const uint8_t *)*text;
	unsigned extra, value;

	if (p[0] < 0x80)
		extra = 0, value = p[0];
	else if ((p[0] & 0xe0) == 0xc0 && p[0] >= 0xc2)
		extra = 1, value = p[0] & 0x1f;
	else if ((p[0] & 0xf0) == 0xe0)
		extra = 2, value = p[0] & 0x0f;
	else if ((p[0] & 0xf8) == 0xf0 && p[0] <= 0xf4)
		extra = 3, value = p[0] & 0x07;
	else
		return -1;
	for (unsigned i = 1; i <= extra; i++) {
		if ((p[i] & 0xc0) != 0x80)
			return -1;
		value = value << 6 | (p[i] & 0x3f);
	}
	if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) ||
	    (value >= 0xd800 && value < 0xe000) || value > 0x10ffff)
		return -1;
	*text += extra + 1;
	return value;
}

int gsm7_septets(uint8_t *out, size_t capacity, const char *utf8)
{
	size_t n = 0;

	while (*utf8) {
		long value = next_utf8(&utf8);
		int septet = -1, escaped = 0;

		if (value < 0)
			return -1;
		for (unsigned i = 0; i < 128 && septet < 0; i++)
			if (gsm7[i] == value && i != 0x1b)
				septet = i;
		for (unsigned i = 0; septet < 0 && i < sizeof(extension) / sizeof(*extension); i++)
			if (extension[i].value == value)
				septet = extension[i].septet, escaped = 1;
		if (septet < 0 || n + escaped + 1 > capacity)
			return -1;
		if (escaped)
			out[n++] = 0x1b;
		out[n++] = septet;
	}
	return n;
}

size_t gsm7_pack(uint8_t *out, const uint8_t *septets, size_t count, size_t first)
{
	size_t start = first * 7 / 8, end = ((first + count) * 7 + 7) / 8;

	if (first * 7 % 8)
		out[start] &= (1u << (first * 7 % 8)) - 1;
	else
		out[start] = 0;
	memset(out + start + 1, 0, end > start + 1 ? end - start - 1 : 0);
	for (size_t j = 0; j < count; j++) {
		size_t bit = (first + j) * 7;

		out[bit / 8] |= septets[j] << (bit % 8);
		if (bit % 8 > 1)
			out[bit / 8 + 1] |= septets[j] >> (8 - bit % 8);
	}
	return end;
}

/* 23.038 6.1.2.3.1: 7 spare bits in the last octet hold CR, or the receiver reads an @ */
size_t gsm7_ussd_pack(uint8_t *out, const uint8_t *septets, size_t count)
{
	size_t bytes = gsm7_pack(out, septets, count, 0);

	if (count % 8 == 7)
		out[bytes - 1] |= 0x0d << 1;
	return bytes;
}

static unsigned septet_at(const uint8_t *p, size_t j)
{
	size_t bit = j * 7;
	unsigned value = p[bit / 8] >> (bit % 8);

	if (bit % 8 > 1)
		value |= (unsigned)p[bit / 8 + 1] << (8 - bit % 8);
	return value & 0x7f;
}

size_t gsm7_unpacked_utf8(char *out, size_t capacity, const uint8_t *septets,
			  size_t count)
{
	size_t at = 0;

	if (capacity)
		*out = 0;
	for (size_t j = 0; j < count; j++) {
		unsigned v = septets[j] & 0x7f, value = v == 0x1b ? ' ' : gsm7[v];

		if (v == 0x1b && j + 1 < count) {
			unsigned e = septets[++j] & 0x7f;

			value = 0xa0;
			for (unsigned i = 0; i < sizeof(extension) / sizeof(*extension); i++)
				if (extension[i].septet == e)
					value = extension[i].value;
		}
		at = utf8_put(out, capacity, at, value);
	}
	return at;
}

size_t gsm7_utf8(char *out, size_t capacity, const uint8_t *packed,
		 size_t bytes, size_t from, size_t count)
{
	size_t at = 0;

	if (capacity)
		*out = 0;
	if ((count * 7 + 7) / 8 > bytes)
		count = bytes * 8 / 7;
	for (size_t j = from; j < count; j++) {
		unsigned v = septet_at(packed, j), value = v == 0x1b ? ' ' : gsm7[v];

		if (v == 0x1b && j + 1 < count) {
			unsigned e = septet_at(packed, ++j);

			value = 0xa0;
			for (unsigned i = 0; i < sizeof(extension) / sizeof(*extension); i++)
				if (extension[i].septet == e)
					value = extension[i].value;
		}
		at = utf8_put(out, capacity, at, value);
	}
	return at;
}

size_t ucs2_utf8(char *out, size_t capacity, const uint8_t *ucs2, size_t bytes)
{
	size_t at = 0;

	if (capacity)
		*out = 0;
	for (size_t i = 0; i + 1 < bytes; i += 2) {
		unsigned value = ucs2[i] << 8 | ucs2[i + 1];

		if (value >= 0xd800 && value < 0xdc00 && i + 3 < bytes) {
			unsigned low = ucs2[i + 2] << 8 | ucs2[i + 3];

			if (low >= 0xdc00 && low < 0xe000) {
				value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
				i += 2;
			}
		}
		if (value >= 0xd800 && value < 0xe000)
			value = 0xfffd;
		at = utf8_put(out, capacity, at, value);
	}
	return at;
}

int utf8_ucs2(uint8_t *out, size_t capacity, const char *utf8)
{
	size_t n = 0;

	while (*utf8) {
		long value = next_utf8(&utf8);

		if (value < 0)
			return -1;
		if (value >= 0x10000) {
			unsigned high = 0xd800 + ((value - 0x10000) >> 10);

			if (n + 2 > capacity)
				return -1;
			out[n++] = high >> 8;
			out[n++] = high;
			value = 0xdc00 + ((value - 0x10000) & 0x3ff);
		}
		if (n + 2 > capacity)
			return -1;
		out[n++] = value >> 8;
		out[n++] = value;
	}
	return n;
}

int cbs_alphabet(uint8_t dcs)
{
	unsigned group = dcs >> 4;

	if (dcs == 0x10)
		return TEXT_GSM7_LANGUAGE;
	if (dcs == 0x11)
		return TEXT_UCS2_LANGUAGE;
	if (group <= 3)
		return group == 1 ? TEXT_UNKNOWN : TEXT_GSM7;
	if (group <= 7 || group == 9) {
		if (group <= 7 && dcs & 0x20)
			return TEXT_UNKNOWN;
		switch (dcs >> 2 & 3) {
		case 0:
			return TEXT_GSM7;
		case 1:
			return TEXT_8BIT;
		case 2:
			return TEXT_UCS2;
		}
		return TEXT_UNKNOWN;
	}
	if (group == 15)
		return dcs & 4 ? TEXT_8BIT : TEXT_GSM7;
	return TEXT_UNKNOWN;
}

size_t ussd_text(char *out, size_t capacity, uint8_t dcs, const uint8_t *data,
		 size_t bytes)
{
	size_t at = 0, count = bytes * 8 / 7;

	if (capacity)
		*out = 0;
	switch (cbs_alphabet(dcs)) {
	case TEXT_GSM7:
	case TEXT_GSM7_LANGUAGE:
		/* the CR that fills 7 spare bits is padding, not text */
		if (count % 8 == 0 && count && septet_at(data, count - 1) == 0x0d)
			count--;
		return gsm7_utf8(out, capacity, data, bytes,
				 cbs_alphabet(dcs) == TEXT_GSM7_LANGUAGE ? 3 : 0, count);
	case TEXT_UCS2:
		return ucs2_utf8(out, capacity, data, bytes);
	case TEXT_UCS2_LANGUAGE:
		return bytes < 2 ? 0 : ucs2_utf8(out, capacity, data + 2, bytes - 2);
	}
	for (size_t i = 0; i < bytes && at + 3 < capacity; i++) {
		static const char digits[] = "0123456789abcdef";

		out[at++] = digits[data[i] >> 4];
		out[at++] = digits[data[i] & 15];
		out[at] = 0;
	}
	return at;
}
