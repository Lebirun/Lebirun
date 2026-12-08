#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <limits.h>

#include <lebirun/vring.h>
#include <lebirun/console.h>
#include <lebirun/pit.h>

extern void terminal_putchar(char c);

typedef uint64_t __attribute__((may_alias, aligned(1))) string_word_t;

void* memset(void* bufptr, int value, size_t size) {
	unsigned char *buf;
	unsigned char byte_val;

	if (!bufptr) return bufptr;
	buf = (unsigned char*) bufptr;
	byte_val = (unsigned char) value;

	if (size >= 16) {
		__asm__ volatile (
			"rep stosb"
			: "+D"(buf), "+c"(size)
			: "a"(byte_val)
			: "memory"
		);
	} else {
		while (size--) *buf++ = byte_val;
	}
	return bufptr;
}

void* memcpy(void* __restrict dstptr, const void* __restrict srcptr, size_t size) {
	unsigned char *dst;
	const unsigned char *src;

	if (!dstptr || !srcptr) return dstptr;
	dst = (unsigned char*) dstptr;
	src = (const unsigned char*) srcptr;

	if (size >= 16) {
		__asm__ volatile (
			"rep movsb"
			: "+S"(src), "+D"(dst), "+c"(size)
			:
			: "memory"
		);
	} else {
		while (size--) *dst++ = *src++;
	}
	return dstptr;
}

void* memmove(void* dstptr, const void* srcptr, size_t size) {
	unsigned char *dst;
	const unsigned char *src;

	if (!dstptr || !srcptr) return dstptr;
	dst = (unsigned char*) dstptr;
	src = (const unsigned char*) srcptr;
	if (dst == src || size == 0) return dstptr;

	if (dst < src) {
		__asm__ volatile (
			"rep movsb"
			: "+S"(src), "+D"(dst), "+c"(size)
			:
			: "memory"
		);
		return dstptr;
	}
	if (dst >= src + size) return memcpy(dstptr, srcptr, size);

	dst += size;
	src += size;
	while (size >= 8) {
		dst -= 8;
		src -= 8;
		size -= 8;
		*(string_word_t *)dst = *(const string_word_t *)src;
	}
	while (size--) *--dst = *--src;
	return dstptr;
}

int memcmp(const void* aptr, const void* bptr, size_t size) {
	const unsigned char* a;
	const unsigned char* b;
	size_t i;

	if (!aptr || !bptr) return (aptr == bptr) ? 0 : (aptr ? 1 : -1);
	a = (const unsigned char*) aptr;
	b = (const unsigned char*) bptr;
	i = 0;
	while (size - i >= 8 &&
	       *(const string_word_t *)(a + i) == *(const string_word_t *)(b + i))
		i += 8;
	for (; i < size; i++) {
		if (a[i] != b[i]) return (int)a[i] - (int)b[i];
	}
	return 0;
}

size_t strlen(const char* str) {
	size_t len;

	if (!str) return 0;
	len = 0;
	while (str[len])
		len++;
	return len;
}

int strcmp(const char* s1, const char* s2) {
	if (s1 == s2) return 0;
	if (!s1) return -1;
	if (!s2) return 1;
	while (*s1 && (*s1 == *s2)) {
		s1++;
		s2++;
	}
	return *(unsigned char*)s1 - *(unsigned char*)s2;
}

int strncmp(const char* s1, const char* s2, size_t n) {
	if (s1 == s2) return 0;
	if (!s1) return -1;
	if (!s2) return 1;
	while (n && *s1 && (*s1 == *s2)) {
		s1++;
		s2++;
		n--;
	}
	if (n == 0) return 0;
	return *(unsigned char*)s1 - *(unsigned char*)s2;
}

char* strcpy(char* dest, const char* src) {
	char* d;

	if (!dest) return dest;
	if (!src) { dest[0] = '\0'; return dest; }
	d = dest;
	while ((*d++ = *src++));
	return dest;
}

char* strncpy(char* dest, const char* src, size_t n) {
	size_t i;

	if (!dest) return dest;
	for (i = 0; i < n && src && src[i]; i++)
		dest[i] = src[i];
	for (; i < n; i++)
		dest[i] = '\0';
	return dest;
}

char* strchr(const char* s, int c) {
	if (!s) return NULL;
	while (*s) {
		if (*s == (char)c) return (char*)s;
		s++;
	}
	return (c == '\0') ? (char*)s : NULL;
}

char* strrchr(const char* s, int c) {
	const char* last;

	if (!s) return NULL;
	last = NULL;
	while (*s) {
		if (*s == (char)c) last = s;
		s++;
	}
	return (c == '\0') ? (char*)s : (char*)last;
}

static void kprint(const char* data, size_t length) {
	size_t i;

	if (!data || length == 0) return;
	if (console_is_initialized() && kprint_is_ready()) {
		kprint_write(0, data, length);
		return;
	}
	for (i = 0; i < length; i++) {
		terminal_putchar(data[i]);
	}
}

static void reverse(char* str, size_t len) {
	size_t i;
	size_t j;
	char tmp;
	if (len == 0) return;
	i = 0;
	j = len - 1;
	while (i < j) {
		tmp = str[i];
		str[i] = str[j];
		str[j] = tmp;
		i++; j--;
	}
}

static size_t utoa64(uint64_t value, char* buf, int base, bool uppercase) {
	char* p;
	char a;
	uint64_t digit;
	size_t len;

	if (base < 2 || base > 36) { buf[0] = '\0'; return 0; }
	p = buf;
	a = uppercase ? 'A' : 'a';
	do {
		digit = value % (uint64_t)base;
		*p++ = (digit < 10) ? (char)('0' + digit) : (char)(a + digit - 10);
		value /= (uint64_t)base;
	} while (value);
	*p = '\0';
	len = (size_t)(p - buf);
	reverse(buf, len);
	return len;
}

static size_t itoa64(int64_t value, char* buf, int base, bool* is_negative) {
	uint64_t uval;

	*is_negative = false;
	if (value < 0 && base == 10) {
		*is_negative = true;
		uval = (uint64_t)(-(value + 1)) + 1;
	} else {
		uval = (uint64_t)value;
	}
	return utoa64(uval, buf, base, false);
}

int vsnprintf(char* buf, size_t size, const char* format, va_list ap) {
	size_t written;
	char numbuf[68];
	int left, zero, plus, space, alt;
	int width;
	int prec;
	int length;
	char spec;
	int i;
	size_t si;
	char c;
	const char *s;
	size_t slen;
	int64_t ival;
	uint64_t uval;
	bool neg;
	size_t len;
	char prefix[2];
	int plen;
	int total;
	int pad;
	int upper;
	void *ptr;
	const char *nil;

	if (!format) return -1;
	written = 0;
	
	#define PUTC(ch) do { \
		if (buf && size > 0 && written < size - 1) buf[written] = (ch); \
		written++; \
	} while(0)
	
	while (*format) {
		if (*format != '%') {
			PUTC(*format);
			format++;
			continue;
		}
		format++;
		if (*format == '%') { PUTC('%'); format++; continue; }
		
		left = 0; zero = 0; plus = 0; space = 0; alt = 0;
		while (*format) {
			if (*format == '-') { left = 1; format++; }
			else if (*format == '0') { zero = 1; format++; }
			else if (*format == '+') { plus = 1; format++; }
			else if (*format == ' ') { space = 1; format++; }
			else if (*format == '#') { alt = 1; format++; }
			else break;
		}
		(void)alt;
		
		width = 0;
		if (*format == '*') {
			width = va_arg(ap, int);
			if (width < 0) { left = 1; width = -width; }
			format++;
		} else {
			while (*format >= '0' && *format <= '9') {
				width = width * 10 + (*format - '0');
				format++;
			}
		}
		
		prec = -1;
		if (*format == '.') {
			format++;
			prec = 0;
			if (*format == '*') {
				prec = va_arg(ap, int);
				format++;
			} else {
				while (*format >= '0' && *format <= '9') {
					prec = prec * 10 + (*format - '0');
					format++;
				}
			}
		}
		
		length = 0;
		if (*format == 'l') { format++; length = 1; if (*format == 'l') { format++; length = 2; } }
		else if (*format == 'h') { format++; length = -1; if (*format == 'h') { format++; length = -2; } }
		else if (*format == 'z') { format++; length = 3; }
		
		spec = *format++;
		if (!spec) break;
		
		switch (spec) {
		case 'c':
			c = (char)va_arg(ap, int);
			if (!left) { for (i = 1; i < width; i++) PUTC(' '); }
			PUTC(c);
			if (left) { for (i = 1; i < width; i++) PUTC(' '); }
			break;
		case 's':
			s = va_arg(ap, const char*);
			if (!s) s = "(null)";
			slen = strlen(s);
			if (prec >= 0 && (size_t)prec < slen) slen = (size_t)prec;
			if (!left) { for (si = slen; si < (size_t)width; si++) PUTC(' '); }
			for (si = 0; si < slen; si++) PUTC(s[si]);
			if (left) { for (si = slen; si < (size_t)width; si++) PUTC(' '); }
			break;
		case 'd':
		case 'i':
			if (length == 2) ival = va_arg(ap, long long);
			else if (length == 1) ival = va_arg(ap, long);
			else if (length == 3) ival = (int64_t)va_arg(ap, size_t);
			else ival = va_arg(ap, int);
			len = itoa64(ival, numbuf, 10, &neg);
			prefix[0] = 0; prefix[1] = 0;
			plen = 0;
			if (neg) { prefix[0] = '-'; plen = 1; }
			else if (plus) { prefix[0] = '+'; plen = 1; }
			else if (space) { prefix[0] = ' '; plen = 1; }
			total = plen + (int)len;
			pad = (width > total) ? (width - total) : 0;
			if (!left && !zero) { for (i = 0; i < pad; i++) PUTC(' '); }
			for (i = 0; i < plen; i++) PUTC(prefix[i]);
			if (!left && zero) { for (i = 0; i < pad; i++) PUTC('0'); }
			for (si = 0; si < len; si++) PUTC(numbuf[si]);
			if (left) { for (i = 0; i < pad; i++) PUTC(' '); }
			break;
		case 'u':
			if (length == 2) uval = va_arg(ap, unsigned long long);
			else if (length == 1) uval = va_arg(ap, unsigned long);
			else if (length == 3) uval = va_arg(ap, size_t);
			else uval = va_arg(ap, unsigned int);
			len = utoa64(uval, numbuf, 10, 0);
			pad = (width > (int)len) ? (width - (int)len) : 0;
			if (!left && !zero) { for (i = 0; i < pad; i++) PUTC(' '); }
			if (!left && zero) { for (i = 0; i < pad; i++) PUTC('0'); }
			for (si = 0; si < len; si++) PUTC(numbuf[si]);
			if (left) { for (i = 0; i < pad; i++) PUTC(' '); }
			break;
		case 'x':
		case 'X':
			upper = (spec == 'X');
			if (length == 2) uval = va_arg(ap, unsigned long long);
			else if (length == 1) uval = va_arg(ap, unsigned long);
			else if (length == 3) uval = va_arg(ap, size_t);
			else uval = va_arg(ap, unsigned int);
			len = utoa64(uval, numbuf, 16, upper);
			pad = (width > (int)len) ? (width - (int)len) : 0;
			if (!left && !zero) { for (i = 0; i < pad; i++) PUTC(' '); }
			if (!left && zero) { for (i = 0; i < pad; i++) PUTC('0'); }
			for (si = 0; si < len; si++) PUTC(numbuf[si]);
			if (left) { for (i = 0; i < pad; i++) PUTC(' '); }
			break;
		case 'p':
			ptr = va_arg(ap, void*);
			if (!ptr) {
				nil = "(nil)";
				for (i = 0; nil[i]; i++) PUTC(nil[i]);
			} else {
				PUTC('0'); PUTC('x');
				len = utoa64((uintptr_t)ptr, numbuf, 16, 0);
				for (si = 0; si < len; si++) PUTC(numbuf[si]);
			}
			break;
		default:
			PUTC(spec);
			break;
		}
	}
	
	if (buf && size > 0) {
		buf[(written < size) ? written : size - 1] = '\0';
	}
	return (int)written;
	#undef PUTC
}

int snprintf(char* buf, size_t size, const char* format, ...) {
	va_list ap;
	int ret;
	va_start(ap, format);
	ret = vsnprintf(buf, size, format, ap);
	va_end(ap);
	return ret;
}

int sprintf(char* buf, const char* format, ...) {
	va_list ap;
	int ret;
	va_start(ap, format);
	ret = vsnprintf(buf, (size_t)-1, format, ap);
	va_end(ap);
	return ret;
}

static int kprint_at_line_start = 1;

int printf(const char* format, ...) {
	va_list ap;
	char buf[512];
	char prefix[24];
	int len;
	int plen;
	uint64_t us;
	uint32_t secs;
	uint32_t frac;
	int queued;

	if (!format) return -1;
	va_start(ap, format);
	len = vsnprintf(buf, sizeof(buf), format, ap);
	va_end(ap);
	if (len <= 0) return len;
	if ((size_t)len >= sizeof(buf)) len = (int)sizeof(buf) - 1;

	if (kprint_at_line_start) {
		us = pit_get_uptime_us();
		secs = (uint32_t)(us / 1000000);
		frac = (uint32_t)(us % 1000000);
		plen = snprintf(prefix, sizeof(prefix), "[%5u.%06u] ", secs, frac);
		if (plen > 0 && (size_t)(len + plen) < sizeof(buf)) {
			memmove(buf + plen, buf, (size_t)len);
			memcpy(buf, prefix, (size_t)plen);
			len += plen;
		}
	}

	queued = klog_enqueue_raw(buf, (size_t)len);
	if (!kprint_is_ready() || queued < 0)
		kprint(buf, (size_t)len);
	kprint_at_line_start = (len > 0 && buf[len - 1] == '\n') ? 1 : 0;
	return len;
}
