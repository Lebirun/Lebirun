#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <limits.h>

#include <lebirun/vring.h>
#include <lebirun/console.h>
#include <lebirun/pit.h>
#include <lebirun/tty.h>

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
	return ((char)c == '\0') ? (char*)s : NULL;
}

char* strrchr(const char* s, int c) {
	const char* last;

	if (!s) return NULL;
	last = NULL;
	while (*s) {
		if (*s == (char)c) last = s;
		s++;
	}
	return ((char)c == '\0') ? (char*)s : (char*)last;
}

static void kprint(const char* data, size_t length) {
	if (!data || length == 0) return;
	if (console_is_initialized() && kprint_is_ready())
		kprint_write(0, data, length);
	else
		terminal_write(data, length);
}

static size_t format_pad(char *buf, size_t capacity, size_t written, size_t count, char c) {
	size_t room;

	if (written < capacity) {
		room = capacity - written;
		memset(buf + written, c, count < room ? count : room);
	}
	return written + count;
}

int vsnprintf(char* buf, size_t size, const char* format, va_list ap) {
	size_t written;
	size_t capacity;
	char numbuf[sizeof(uint64_t) * 3];
	char *digits;
	int left, zero, plus, space, alt;
	int width;
	int prec;
	int length;
	char spec;
	char c;
	char sign, hex_prefix;
	const char *s;
	size_t len;
	size_t pad, zeros;
	size_t room;
	int64_t ival;
	uint64_t uval;
	unsigned digit, base;

	if (!format) return -1;
	written = 0;
	capacity = buf && size ? size - 1 : 0;

	#define PUTC(ch) do { \
		if (written < capacity) buf[written] = (ch); \
		written++; \
	} while(0)

	while (*format && written <= INT_MAX) {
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
		
		width = 0;
		if (*format == '*') {
			width = va_arg(ap, int);
			if (width == INT_MIN) goto overflow;
			if (width < 0) { left = 1; width = -width; }
			format++;
		} else {
			while (*format >= '0' && *format <= '9') {
				if (width > (INT_MAX - (*format - '0')) / 10) goto overflow;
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
					if (prec > (INT_MAX - (*format - '0')) / 10) goto overflow;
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
		
		sign = 0;
		hex_prefix = 0;
		zeros = 0;
		digits = numbuf + sizeof(numbuf);
		switch (spec) {
		case 'c':
			c = (char)va_arg(ap, int);
			s = &c;
			len = 1;
			zero = 0;
			break;
		case 's':
			s = va_arg(ap, const char*);
			if (!s) s = "(null)";
			if (prec < 0) len = strlen(s);
			else for (len = 0; len < (size_t)prec && s[len]; len++);
			zero = 0;
			break;
		case 'd':
		case 'i':
		case 'u':
		case 'o':
		case 'x':
		case 'X':
		case 'p':
			if (spec == 'p') {
				uval = (uintptr_t)va_arg(ap, void*);
				width = 0;
				if (!uval) {
					s = "(nil)";
					len = 5;
					break;
				}
			} else if (spec == 'd' || spec == 'i') {
				if (length == 2) ival = va_arg(ap, long long);
				else if (length == 1) ival = va_arg(ap, long);
				else if (length == 3) ival = (int64_t)va_arg(ap, size_t);
				else ival = va_arg(ap, int);
				if (length == -1) ival = (short)ival;
				if (length == -2) ival = (signed char)ival;
				uval = (uint64_t)ival;
				if (ival < 0) {
					sign = '-';
					uval = -uval;
				} else if (plus) sign = '+';
				else if (space) sign = ' ';
			} else {
				if (length == 2) uval = va_arg(ap, unsigned long long);
				else if (length == 1) uval = va_arg(ap, unsigned long);
				else if (length == 3) uval = va_arg(ap, size_t);
				else if (length == -1) uval = (unsigned short)va_arg(ap, int);
				else if (length == -2) uval = (unsigned char)va_arg(ap, int);
				else uval = va_arg(ap, unsigned int);
			}
			base = spec == 'o' ? 8 : spec == 'x' || spec == 'X' || spec == 'p' ? 16 : 10;
			if (uval && (spec == 'p' || (alt && base == 16)))
				hex_prefix = spec == 'X' ? 'X' : 'x';
			if (uval || prec != 0) {
				do {
					digit = uval % base;
					*--digits = digit < 10 ? '0' + digit :
						(spec == 'X' ? 'A' : 'a') + digit - 10;
					uval /= base;
				} while (uval);
			}
			s = digits;
			len = numbuf + sizeof(numbuf) - digits;
			if (prec >= 0) {
				zero = 0;
				if ((size_t)prec > len) zeros = (size_t)prec - len;
			}
			if (alt && base == 8 && !zeros && (!len || *digits != '0')) zeros = 1;
			break;
		default:
			PUTC(spec);
			continue;
		}

		pad = len + (sign != 0) + (hex_prefix ? 2 : 0) + zeros;
		pad = width > 0 && (size_t)width > pad ? (size_t)width - pad : 0;
		if (pad && !left && !zero) written = format_pad(buf, capacity, written, pad, ' ');
		if (sign) PUTC(sign);
		if (hex_prefix) {
			PUTC('0');
			PUTC(hex_prefix);
		}
		if (pad && !left && zero) zeros += pad;
		written = format_pad(buf, capacity, written, zeros, '0');
		if (written < capacity && len) {
			room = capacity - written;
			memcpy(buf + written, s, len < room ? len : room);
		}
		written += len;
		if (pad && left) written = format_pad(buf, capacity, written, pad, ' ');
	}

	if (buf && size > 0) {
		buf[(written < size) ? written : size - 1] = '\0';
	}
	return written <= INT_MAX ? (int)written : -1;
overflow:
	if (capacity) buf[written < capacity ? written : capacity] = '\0';
	else if (buf && size) buf[0] = '\0';
	return -1;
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

static int kprint_vprintf(int console_id, const char* format, va_list ap) {
	char buf[512];
	char prefix[24];
	int len;
	int plen;
	uint64_t us;
	uint32_t secs;
	uint32_t frac;
	int queued;

	if (!format) return -1;
	len = vsnprintf(buf, sizeof(buf), format, ap);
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

	queued = klog_enqueue_console(console_id, buf, (size_t)len);
	if (!kprint_is_ready() || queued < 0) {
		if (console_id < 0 || !console_is_initialized())
			kprint(buf, (size_t)len);
		else
			console_write_to(console_id, buf, (size_t)len);
	}
	kprint_at_line_start = (len > 0 && buf[len - 1] == '\n') ? 1 : 0;
	return len;
}

int printf(const char* format, ...) {
	va_list ap;
	int len;

	va_start(ap, format);
	len = kprint_vprintf(-1, format, ap);
	va_end(ap);
	return len;
}

int kprint_console_printf(int console_id, const char* format, ...) {
	va_list ap;
	int len;

	va_start(ap, format);
	len = kprint_vprintf(console_id, format, ap);
	va_end(ap);
	return len;
}
