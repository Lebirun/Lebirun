#include <lebirun/mem_map.h>
#include <lebirun/crypto.h>
#include <lebirun/rng.h>
#include <lebirun/task.h>
#include <string.h>
#include "tls_int.h"
#include "pqc/fips202.h"
#include "pqc/pqc.h"

static const uint8_t hrr_random[32] = {
    0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
    0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
    0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
    0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C
};

static const uint8_t empty_hash[32] = {
    0xE3, 0xB0, 0xC4, 0x42, 0x98, 0xFC, 0x1C, 0x14,
    0x9A, 0xFB, 0xF4, 0xC8, 0x99, 0x6F, 0xB9, 0x24,
    0x27, 0xAE, 0x41, 0xE4, 0x64, 0x9B, 0x93, 0x4C,
    0xA4, 0x95, 0x99, 0x1B, 0x78, 0x52, 0xB8, 0x55
};

typedef struct {
    uint8_t *buf;
    uint64_t len;
    uint64_t cap;
} hs_buf_t;

static void hs_free(hs_buf_t *b) {
    if (b->buf) {
        memset(b->buf, 0, b->len);
        kfree(b->buf);
    }
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
}

static int hs_reserve(hs_buf_t *b, uint64_t extra) {
    uint8_t *grown;
    uint64_t need;
    uint64_t cap;

    need = b->len + extra;
    if (need < b->len)
        return -1;
    if (need <= b->cap)
        return 0;
    cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > UINT64_MAX / 2)
            return -1;
        cap *= 2;
    }
    grown = krealloc(b->buf, (size_t)cap);
    if (!grown)
        return -1;
    b->buf = grown;
    b->cap = cap;
    return 0;
}

static int hs_bytes(hs_buf_t *b, const uint8_t *data, uint64_t len) {
    if (len > 0 && !data)
        return -1;
    if (hs_reserve(b, len) < 0)
        return -1;
    if (len > 0)
        memcpy(b->buf + b->len, data, (size_t)len);
    b->len += len;
    return 0;
}

#define LEBTLS_GROUP_X25519 0x001d
#define LEBTLS_GROUP_X25519_MLKEM768 0x11ec
#define LEBTLS_GROUP_MLKEM1024 0x0202

#define LEBTLS_EXT_SERVER_NAME 0
#define LEBTLS_EXT_SUPPORTED_GROUPS 10
#define LEBTLS_EXT_SIGNATURE_ALGORITHMS 13
#define LEBTLS_EXT_SUPPORTED_VERSIONS 43
#define LEBTLS_EXT_COOKIE 44
#define LEBTLS_EXT_KEY_SHARE 51

#define LEBTLS_ALERT_FATAL 2
#define LEBTLS_ALERT_ILLEGAL_PARAMETER 47
#define LEBTLS_ALERT_INTERNAL_ERROR 80

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint8_t *put_u16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
    return p + 2;
}

static int send_client_hello(tls_conn_t *conn, sha256_ctx_t *transcript,
                             const uint8_t rnd[32], const uint8_t xpriv[32],
                             uint8_t *kem_priv, const uint8_t *cookie,
                             size_t cookie_len, int retry) {
    static const uint16_t groups[] = {
        LEBTLS_GROUP_X25519_MLKEM768, LEBTLS_GROUP_MLKEM1024, LEBTLS_GROUP_X25519
    };
    static const uint16_t signatures[] = {
        LEBTLS_SIG_MLDSA87, 0x0804, 0x0403, 0x0503
    };
    uint8_t *msg;
    uint8_t *p;
    const uint8_t *share;
    size_t host_len;
    size_t share_len;
    size_t ext_len;
    size_t msg_len;
    size_t off;
    size_t len;
    size_t i;
    int rc;

    host_len = strlen(conn->host);
    if (host_len == 0 || host_len > 253)
        return -1;
    share_len = retry ? 4 + MLKEM1024_PUBLIC_KEY_SIZE :
                       8 + MLKEM768_PUBLIC_KEY_SIZE + 64;
    ext_len = 9 + host_len + 7 + 6 + sizeof(groups) + 6 + sizeof(signatures) + 6 + share_len;
    if (cookie_len)
        ext_len += 4 + cookie_len;
    if (ext_len > UINT16_MAX)
        return -1;
    msg_len = 47 + ext_len;
    msg = kmalloc(msg_len);
    if (!msg)
        return -1;
    rc = -1;
    msg[0] = LEBTLS_HS_CLIENT_HELLO;
    msg[1] = (uint8_t)((msg_len - 4) >> 16);
    p = put_u16(msg + 2, (uint16_t)(msg_len - 4));
    p = put_u16(p, 0x0303);
    memcpy(p, rnd, 32);
    p += 32;
    *p++ = 0;
    p = put_u16(p, 2);
    p = put_u16(p, LEBTLS_SUITE_AES_128_GCM_SHA256);
    *p++ = 1;
    *p++ = 0;
    p = put_u16(p, (uint16_t)ext_len);

    p = put_u16(p, LEBTLS_EXT_SERVER_NAME);
    p = put_u16(p, (uint16_t)(host_len + 5));
    p = put_u16(p, (uint16_t)(host_len + 3));
    *p++ = 0;
    p = put_u16(p, (uint16_t)host_len);
    memcpy(p, conn->host, host_len);
    p += host_len;

    p = put_u16(p, LEBTLS_EXT_SUPPORTED_VERSIONS);
    p = put_u16(p, 3);
    *p++ = 2;
    p = put_u16(p, 0x0304);

    p = put_u16(p, LEBTLS_EXT_SIGNATURE_ALGORITHMS);
    p = put_u16(p, 2 + sizeof(signatures));
    p = put_u16(p, sizeof(signatures));
    for (i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++)
        p = put_u16(p, signatures[i]);

    p = put_u16(p, LEBTLS_EXT_SUPPORTED_GROUPS);
    p = put_u16(p, 2 + sizeof(groups));
    p = put_u16(p, sizeof(groups));
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
        p = put_u16(p, groups[i]);

    if (cookie_len) {
        p = put_u16(p, LEBTLS_EXT_COOKIE);
        p = put_u16(p, (uint16_t)cookie_len);
        memcpy(p, cookie, cookie_len);
        p += cookie_len;
    }

    p = put_u16(p, LEBTLS_EXT_KEY_SHARE);
    p = put_u16(p, (uint16_t)(2 + share_len));
    p = put_u16(p, (uint16_t)share_len);
    if (retry) {
        p = put_u16(p, LEBTLS_GROUP_MLKEM1024);
        p = put_u16(p, MLKEM1024_PUBLIC_KEY_SIZE);
        if (mlkem1024_keypair(p, kem_priv) != 0)
            goto out;
    } else {
        p = put_u16(p, LEBTLS_GROUP_X25519_MLKEM768);
        p = put_u16(p, MLKEM768_PUBLIC_KEY_SIZE + 32);
        if (mlkem768_keypair(p, kem_priv) != 0)
            goto out;
        p += MLKEM768_PUBLIC_KEY_SIZE;
        if (lebtls_x25519_pub(xpriv, p) < 0)
            goto out;
        share = p;
        p = put_u16(p + 32, LEBTLS_GROUP_X25519);
        p = put_u16(p, 32);
        memcpy(p, share, 32);
    }

    sha256_update(transcript, msg, msg_len);
    for (off = 0; off < msg_len; off += len) {
        len = msg_len - off;
        if (len > 16384)
            len = 16384;
        if (lebtls_rec_send(conn->tcp, LEBTLS_RT_HANDSHAKE, msg + off, len) < 0)
            goto out;
    }
    rc = 0;

out:
    kfree(msg);
    return rc;
}

static void transcript_hash(const sha256_ctx_t *transcript, uint8_t out[32]) {
    sha256_ctx_t snapshot;

    snapshot = *transcript;
    sha256_final(&snapshot, out);
}

static int parse_server_hello(const uint8_t *msg, size_t len, int retry,
                              uint16_t *group, const uint8_t **share,
                              const uint8_t **cookie, size_t *cookie_len) {
    const uint8_t *p;
    const uint8_t *end;
    size_t ext_len;
    uint16_t ext_type;
    int saw_ver;
    int hrr;

    if (len < 44 || msg[0] != 2 ||
        (((size_t)msg[1] << 16) | get_u16(msg + 2)) != len - 4 ||
        get_u16(msg + 4) != 0x0303 || msg[38] != 0 ||
        get_u16(msg + 39) != LEBTLS_SUITE_AES_128_GCM_SHA256 || msg[41] != 0 ||
        get_u16(msg + 42) != len - 44)
        return -1;
    hrr = crypto_constant_compare(msg + 6, hrr_random, sizeof(hrr_random)) == 0;
    if (hrr && retry)
        return -1;
    *group = 0;
    *share = NULL;
    *cookie = NULL;
    *cookie_len = 0;
    saw_ver = 0;
    p = msg + 44;
    end = msg + len;
    while ((size_t)(end - p) >= 4) {
        ext_type = get_u16(p);
        ext_len = get_u16(p + 2);
        p += 4;
        if (ext_len > (size_t)(end - p))
            return -1;
        switch (ext_type) {
        case LEBTLS_EXT_SUPPORTED_VERSIONS:
            if (saw_ver || ext_len != 2 || get_u16(p) != 0x0304)
                return -1;
            saw_ver = 1;
            break;
        case LEBTLS_EXT_KEY_SHARE:
            if (*group || ext_len < 2)
                return -1;
            *group = get_u16(p);
            if (hrr) {
                if (ext_len != 2 || *group != LEBTLS_GROUP_MLKEM1024)
                    return -1;
                break;
            }
            if (ext_len < 4 || get_u16(p + 2) != ext_len - 4)
                return -1;
            if (retry) {
                if (*group != LEBTLS_GROUP_MLKEM1024 || ext_len != 4 + MLKEM1024_CIPHERTEXT_SIZE)
                    return -1;
            } else if (*group == LEBTLS_GROUP_X25519_MLKEM768) {
                if (ext_len != 4 + MLKEM768_CIPHERTEXT_SIZE + 32)
                    return -1;
            } else if (*group != LEBTLS_GROUP_X25519 || ext_len != 4 + 32) {
                return -1;
            }
            *share = p + 4;
            break;
        case LEBTLS_EXT_COOKIE:
            if (!hrr || *cookie || ext_len < 3 || get_u16(p) != ext_len - 2)
                return -1;
            *cookie = p;
            *cookie_len = ext_len;
            break;
        default:
            return -1;
        }
        p += ext_len;
    }
    if (p != end || !saw_ver || !*group)
        return -1;
    return hrr;
}

static int recv_server_hello(tls_conn_t *conn, hs_buf_t *hello, int retry) {
    uint8_t type;
    uint8_t *rec;
    uint64_t len;
    size_t expected;
    int rc;

    for (;;) {
        if (lebtls_rec_recv(conn, &type, &rec, &len, 15000) <= 0)
            return -1;
        if (retry && hello->len == 0 && type == 20 && len == 1 && rec[0] == 1) {
            kfree(rec);
            continue;
        }
        if (type != LEBTLS_RT_HANDSHAKE || len == 0) {
            kfree(rec);
            return -1;
        }
        if (hello->len == 0) {
            hello->buf = rec;
            hello->len = len;
            hello->cap = len;
        } else {
            rc = hs_bytes(hello, rec, len);
            kfree(rec);
            if (rc < 0)
                return -1;
        }
        if (hello->buf[0] != 2)
            return -1;
        if (hello->len < 4)
            continue;
        expected = 4 + (((size_t)hello->buf[1] << 16) | get_u16(hello->buf + 2));
        if (expected > 44 + UINT16_MAX || hello->len > expected)
            return -1;
        if (hello->len == expected)
            return 0;
    }
}

static int exchange_keys(tls_conn_t *conn, sha256_ctx_t *transcript,
                          uint8_t shared[64]) {
    hs_buf_t hello;
    uint8_t rnd[32];
    uint8_t xpriv[32];
    uint8_t message_hash[36];
    uint8_t alert[2];
    uint8_t *kem_priv;
    size_t kem_priv_len;
    const uint8_t *share;
    const uint8_t *cookie;
    size_t cookie_len;
    uint16_t group;
    int retry;
    int rc;

    memset(&hello, 0, sizeof(hello));
    rng_fill(rnd, sizeof(rnd));
    rng_fill(xpriv, sizeof(xpriv));
    kem_priv_len = MLKEM768_SECRET_KEY_SIZE;
    kem_priv = kmalloc(kem_priv_len);
    alert[0] = LEBTLS_ALERT_FATAL;
    alert[1] = 0;
    rc = -1;
    if (!kem_priv || send_client_hello(conn, transcript, rnd, xpriv, kem_priv,
                                      NULL, 0, 0) < 0 ||
        recv_server_hello(conn, &hello, 0) < 0)
        goto out;
    retry = parse_server_hello(hello.buf, hello.len, 0, &group, &share, &cookie, &cookie_len);
    if (retry < 0) {
        alert[1] = LEBTLS_ALERT_ILLEGAL_PARAMETER;
        goto out;
    }
    if (retry) {
        message_hash[0] = 254;
        message_hash[1] = 0;
        put_u16(message_hash + 2, 32);
        sha256_final(transcript, message_hash + 4);
        sha256_init(transcript);
        sha256_update(transcript, message_hash, sizeof(message_hash));
        sha256_update(transcript, hello.buf, hello.len);
        pqc_wipe(kem_priv, kem_priv_len);
        kfree(kem_priv);
        kem_priv_len = MLKEM1024_SECRET_KEY_SIZE;
        kem_priv = kmalloc(kem_priv_len);
        if (!kem_priv || send_client_hello(conn, transcript, rnd, xpriv, kem_priv,
                                          cookie, cookie_len, 1) < 0)
            goto out;
        hs_free(&hello);
        if (recv_server_hello(conn, &hello, 1) < 0)
            goto out;
        if (parse_server_hello(hello.buf, hello.len, 1, &group, &share, &cookie, &cookie_len) < 0) {
            alert[1] = LEBTLS_ALERT_ILLEGAL_PARAMETER;
            goto out;
        }
    }

    if (group == LEBTLS_GROUP_X25519_MLKEM768) {
        if (mlkem768_dec(shared, share, kem_priv) != 0) {
            alert[1] = LEBTLS_ALERT_INTERNAL_ERROR;
            goto out;
        }
        if (lebtls_x25519_shared(xpriv, share + MLKEM768_CIPHERTEXT_SIZE, shared + MLKEM_SHARED_SIZE) < 0) {
            alert[1] = LEBTLS_ALERT_ILLEGAL_PARAMETER;
            goto out;
        }
        rc = 64;
    } else if (group == LEBTLS_GROUP_MLKEM1024) {
        if (mlkem1024_dec(shared, share, kem_priv) != 0) {
            alert[1] = LEBTLS_ALERT_INTERNAL_ERROR;
            goto out;
        }
        rc = MLKEM_SHARED_SIZE;
    } else {
        if (lebtls_x25519_shared(xpriv, share, shared) < 0) {
            alert[1] = LEBTLS_ALERT_ILLEGAL_PARAMETER;
            goto out;
        }
        rc = 32;
    }
    sha256_update(transcript, hello.buf, hello.len);

out:
    if (kem_priv) {
        pqc_wipe(kem_priv, kem_priv_len);
        kfree(kem_priv);
    }
    pqc_wipe(xpriv, sizeof(xpriv));
    hs_free(&hello);
    if (alert[1])
        lebtls_rec_send(conn->tcp, LEBTLS_RT_ALERT, alert, sizeof(alert));
    return rc;
}

static int hs_next_message(hs_buf_t *stream, uint8_t *type_out,
                           const uint8_t **body_out, uint64_t *body_len_out) {
    uint64_t blen;

    if (!stream || !type_out || !body_out || !body_len_out)
        return -1;
    if (stream->len < 4)
        return 1;
    blen = ((uint64_t)stream->buf[1] << 16) |
           ((uint64_t)stream->buf[2] << 8) | stream->buf[3];
    if (stream->len < 4 + blen)
        return 1;
    *type_out = stream->buf[0];
    *body_out = stream->buf + 4;
    *body_len_out = blen;
    return 0;
}

static void hs_consume(sha256_ctx_t *transcript, hs_buf_t *stream, uint64_t msg_len) {
    uint64_t len;

    len = 4 + msg_len;
    sha256_update(transcript, stream->buf, len);
    stream->len -= len;
    if (stream->len)
        memmove(stream->buf, stream->buf + len, (size_t)stream->len);
    else
        hs_free(stream);
}

static const char cert_verify_ctx[] = "TLS 1.3, server CertificateVerify";

int lebtls_skip_post_handshake(const uint8_t *pt, uint64_t pt_len) {
    uint64_t off;

    off = 0;
    while (off < pt_len) {
        uint64_t blen;

        if (pt_len - off < 4)
            return -1;
        if (pt[off] == 24)
            return -1;
        if (pt[off] != 4)
            return -1;
        blen = ((uint64_t)pt[off + 1] << 16) |
               ((uint64_t)pt[off + 2] << 8) | pt[off + 3];
        if (blen > pt_len - off - 4)
            return -1;
        off += 4 + blen;
    }
    return off == pt_len ? 0 : -1;
}

int lebtls_handshake(tls_conn_t *conn) {
    sha256_ctx_t transcript;
    hs_buf_t stream;
    uint8_t type;
    uint8_t *rec;
    uint64_t rec_len;
    uint8_t shared[64];
    size_t shared_len;
    uint8_t early[32];
    uint8_t derived[32];
    uint8_t hs_secret[32];
    uint8_t zeros[32];
    uint8_t th[32];
    uint8_t fin_key[32];
    uint8_t cfin_key[32];
    const uint8_t *msg_body;
    uint64_t msg_len;
    uint8_t *leaf_n;
    size_t leaf_n_len;
    uint8_t *leaf_e;
    uint8_t *leaf_mldsa;
    size_t leaf_e_len;
    int leaf_type;
    int leaf_bits;
    uint8_t leaf_qx[48];
    uint8_t leaf_qy[48];
    unsigned int rounds;
    int r;
    int stage;

    if (!conn)
        return -1;
    sha256_init(&transcript);
    memset(&stream, 0, sizeof(stream));
    leaf_n = NULL;
    leaf_e = NULL;
    leaf_mldsa = NULL;
    leaf_n_len = 0;
    leaf_e_len = 0;
    leaf_type = 0;
    leaf_bits = 0;
    memset(leaf_qx, 0, sizeof(leaf_qx));
    memset(leaf_qy, 0, sizeof(leaf_qy));
    pqc_wipe(shared, sizeof(shared));
    stage = 0;

    r = exchange_keys(conn, &transcript, shared);
    if (r < 0)
        goto fail;
    shared_len = (size_t)r;

    memset(zeros, 0, sizeof(zeros));
    if (lebtls_hkdf_extract(NULL, 0, zeros, sizeof(zeros), early) < 0)
        goto fail;
    if (lebtls_hkdf_label(early, "derived", empty_hash, sizeof(empty_hash),
                          derived, 32) < 0)
        goto fail;
    if (lebtls_hkdf_extract(derived, sizeof(derived), shared,
                            shared_len, hs_secret) < 0)
        goto fail;
    pqc_wipe(shared, sizeof(shared));
    memset(derived, 0, sizeof(derived));
    transcript_hash(&transcript, th);
    {
        uint8_t secret[32];

        if (lebtls_hkdf_label(hs_secret, "s hs traffic", th, sizeof(th),
                              secret, sizeof(secret)) < 0)
            goto fail;
        if (lebtls_hkdf_label(secret, "key", NULL, 0, conn->hs_key_rx, 16) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        if (lebtls_hkdf_label(secret, "iv", NULL, 0, conn->hs_iv_rx, 12) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        if (lebtls_hkdf_label(secret, "finished", NULL, 0, fin_key,
                              sizeof(fin_key)) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        memset(secret, 0, sizeof(secret));
        if (lebtls_hkdf_label(hs_secret, "c hs traffic", th, sizeof(th),
                              secret, sizeof(secret)) < 0)
            goto fail;
        if (lebtls_hkdf_label(secret, "key", NULL, 0, conn->hs_key_tx, 16) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        if (lebtls_hkdf_label(secret, "iv", NULL, 0, conn->hs_iv_tx, 12) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        if (lebtls_hkdf_label(secret, "finished", NULL, 0, cfin_key,
                              sizeof(cfin_key)) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        memset(secret, 0, sizeof(secret));
    }

    rounds = 0;
    stage = 0;
    {
        unsigned int idle_count;

        idle_count = 0;
        for (;;) {
        uint8_t inner;
        uint8_t *pt;
        uint64_t pt_len;

        if (rounds >= 128)
            goto fail;
        rounds++;
        if (task_has_pending_signals())
            goto fail;
        r = lebtls_rec_recv(conn, &type, &rec, &rec_len, 15000);
        if (r < 0)
            goto fail;
        if (r == 0) {
            idle_count++;
            if (idle_count > 3)
                goto fail;
            continue;
        }
        idle_count = 0;
        if (type == 0x14) {
            kfree(rec);
            continue;
        }
        if (type != LEBTLS_RT_APP_DATA) {
            kfree(rec);
            goto fail;
        }
        pt = NULL;
        pt_len = 0;
        if (lebtls_traffic_open(&conn->hs_read_seq, conn->hs_key_rx,
                                conn->hs_iv_rx, rec, rec_len, &pt, &pt_len,
                                &inner) < 0) {
            kfree(rec);
            goto fail;
        }
        kfree(rec);
        if (inner != LEBTLS_RT_HANDSHAKE) {
            if (pt)
                kfree(pt);
            goto fail;
        }
        if (!stream.len) {
            hs_free(&stream);
            stream.buf = pt;
            stream.len = pt_len;
            stream.cap = pt_len;
        } else {
            r = hs_bytes(&stream, pt, pt_len);
            kfree(pt);
            if (r < 0)
                goto fail;
        }
        for (;;) {
            r = hs_next_message(&stream, &type, &msg_body, &msg_len);
            if (r < 0)
                goto fail;
            if (r > 0)
                break;
            if (stage == 0 && type != 8)
                goto fail;
            if (stage == 1 && type != 11)
                goto fail;
            if (stage == 2 && type != 15)
                goto fail;
            if (stage == 3 && type != 20)
                goto fail;
            if (stage > 3)
                goto fail;
            if (stage == 0) {
                hs_consume(&transcript, &stream, msg_len);
                stage = 1;
                continue;
            }
            if (stage == 1) {
                if (lebtls_verify_server_certs(msg_body, (size_t)msg_len,
                                               conn->host, &leaf_type,
                                               &leaf_bits, &leaf_n,
                                               &leaf_n_len, &leaf_e,
                                               &leaf_e_len, leaf_qx,
                                               leaf_qy, &leaf_mldsa) < 0)
                    goto fail;
                hs_consume(&transcript, &stream, msg_len);
                stage = 2;
                continue;
            }
            if (stage == 2) {
                uint8_t content[64 + sizeof(cert_verify_ctx) + 32];
                const uint8_t *sig;
                uint64_t sig_len;
                uint16_t cv_alg;

                if (msg_len < 4)
                    goto fail;
                cv_alg = (uint16_t)(((uint16_t)msg_body[0] << 8) | msg_body[1]);
                if (cv_alg != LEBTLS_SIG_MLDSA87 && cv_alg != 0x0804 &&
                    cv_alg != 0x0403 && cv_alg != 0x0503)
                    goto fail;
                sig_len = ((uint64_t)msg_body[2] << 8) | msg_body[3];
                if (sig_len + 4 != msg_len)
                    goto fail;
                sig = msg_body + 4;
                memset(content, 0x20, 64);
                memcpy(content + 64, cert_verify_ctx, sizeof(cert_verify_ctx));
                transcript_hash(&transcript, content + 64 + sizeof(cert_verify_ctx));
                if (cv_alg == LEBTLS_SIG_MLDSA87) {
                    r = leaf_type == LEBTLS_KEY_MLDSA87 ?
                        mldsa87_verify(leaf_mldsa, content, sizeof(content), sig, (size_t)sig_len) : -1;
                } else if (cv_alg == 0x0804) {
                    if (leaf_type != LEBTLS_KEY_RSA)
                        goto fail;
                    r = lebtls_rsa_pss_verify_msg(leaf_n, leaf_n_len, leaf_e,
                                                  leaf_e_len, content,
                                                  sizeof(content), sig,
                                                  (size_t)sig_len);
                } else {
                    uint8_t rr[48];
                    uint8_t ss[48];
                    size_t coord;
                    int ec_ok;

                    ec_ok = leaf_type == LEBTLS_KEY_EC &&
                            ((cv_alg == 0x0403 && leaf_bits == 256) ||
                             (cv_alg == 0x0503 && leaf_bits == 384));
                    if (ec_ok) {
                        uint8_t digest[48];

                        coord = leaf_bits == 384 ? 48 : 32;
                        r = lebtls_ecdsa_sig_parse(sig, (size_t)sig_len, rr,
                                                   ss, coord);
                        if (r == 0) {
                            if (leaf_bits == 384) {
                                sha384_hash(content, sizeof(content), digest);
                                r = lebtls_ecdsa384_verify(leaf_qx, leaf_qy,
                                                           digest,
                                                           sizeof(digest), rr,
                                                           ss);
                            } else {
                                sha256_hash(content, sizeof(content), digest);
                                r = lebtls_ecdsa_verify(leaf_qx, leaf_qy,
                                                        digest, 32, rr, ss);
                            }
                            memset(digest, 0, sizeof(digest));
                        }
                    } else {
                        r = -1;
                    }
                    memset(rr, 0, sizeof(rr));
                    memset(ss, 0, sizeof(ss));
                }
                if (r < 0)
                    goto fail;
                if (leaf_n) {
                    memset(leaf_n, 0, leaf_n_len);
                    kfree(leaf_n);
                    leaf_n = NULL;
                }
                if (leaf_e) {
                    memset(leaf_e, 0, leaf_e_len);
                    kfree(leaf_e);
                    leaf_e = NULL;
                }
                kfree(leaf_mldsa);
                leaf_mldsa = NULL;
                memset(leaf_qx, 0, sizeof(leaf_qx));
                memset(leaf_qy, 0, sizeof(leaf_qy));
                hs_consume(&transcript, &stream, msg_len);
                stage = 3;
                continue;
            }
            {
                uint8_t expect[32];
                uint8_t fh[32];

                if (msg_len != 32)
                    goto fail;
                transcript_hash(&transcript, fh);
                hmac_sha256(fin_key, sizeof(fin_key), fh, sizeof(fh), expect);
                memset(fh, 0, sizeof(fh));
                if (crypto_constant_compare(expect, msg_body, 32) != 0) {
                    memset(expect, 0, sizeof(expect));
                    goto fail;
                }
                memset(expect, 0, sizeof(expect));
                hs_consume(&transcript, &stream, msg_len);
                stage = 4;
                break;
            }
        }
        if (stage == 4)
            break;
    }
    }
    {
        uint8_t finished[36];
        uint8_t secret[32];
        uint8_t master[32];
        uint8_t *fin;
        uint64_t fin_len;

        if (stream.len != 0)
            goto fail;
        hs_free(&stream);
        transcript_hash(&transcript, th);
        if (lebtls_hkdf_label(hs_secret, "derived", empty_hash,
                              sizeof(empty_hash), derived, 32) < 0)
            goto fail;
        if (lebtls_hkdf_extract(derived, sizeof(derived), zeros,
                                sizeof(zeros), master) < 0) {
            memset(derived, 0, sizeof(derived));
            goto fail;
        }
        memset(derived, 0, sizeof(derived));
        if (lebtls_hkdf_label(master, "c ap traffic", th, sizeof(th),
                              secret, sizeof(secret)) < 0) {
            memset(master, 0, sizeof(master));
            goto fail;
        }
        if (lebtls_hkdf_label(secret, "key", NULL, 0, conn->app_key_tx, 16) < 0 ||
            lebtls_hkdf_label(secret, "iv", NULL, 0, conn->app_iv_tx, 12) < 0) {
            memset(secret, 0, sizeof(secret));
            memset(master, 0, sizeof(master));
            goto fail;
        }
        memset(secret, 0, sizeof(secret));
        if (lebtls_hkdf_label(master, "s ap traffic", th, sizeof(th),
                              secret, sizeof(secret)) < 0) {
            memset(master, 0, sizeof(master));
            goto fail;
        }
        memset(master, 0, sizeof(master));
        if (lebtls_hkdf_label(secret, "key", NULL, 0, conn->app_key_rx, 16) < 0 ||
            lebtls_hkdf_label(secret, "iv", NULL, 0, conn->app_iv_rx, 12) < 0) {
            memset(secret, 0, sizeof(secret));
            goto fail;
        }
        memset(secret, 0, sizeof(secret));

        finished[0] = 20;
        finished[1] = 0;
        put_u16(finished + 2, 32);
        hmac_sha256(cfin_key, sizeof(cfin_key), th, sizeof(th), finished + 4);
        memset(cfin_key, 0, sizeof(cfin_key));
        fin = NULL;
        fin_len = 0;
        if (lebtls_traffic_seal(&conn->hs_write_seq, conn->hs_key_tx,
                                conn->hs_iv_tx, LEBTLS_RT_HANDSHAKE,
                                finished, sizeof(finished), &fin, &fin_len) < 0)
            goto fail;
        memset(finished, 0, sizeof(finished));
        if (tcp_send(conn->tcp, fin, fin_len) != (int)fin_len) {
            kfree(fin);
            goto fail;
        }
        kfree(fin);
    }
    memset(conn->hs_key_tx, 0, sizeof(conn->hs_key_tx));
    memset(conn->hs_key_rx, 0, sizeof(conn->hs_key_rx));
    memset(conn->hs_iv_tx, 0, sizeof(conn->hs_iv_tx));
    memset(conn->hs_iv_rx, 0, sizeof(conn->hs_iv_rx));
    memset(early, 0, sizeof(early));
    memset(hs_secret, 0, sizeof(hs_secret));
    memset(zeros, 0, sizeof(zeros));
    memset(th, 0, sizeof(th));
    memset(cfin_key, 0, sizeof(cfin_key));
    if (conn->host) {
        kfree(conn->host);
        conn->host = NULL;
    }
    conn->handshake_done = 1;
    return 0;

fail:
    hs_free(&stream);
    kfree(leaf_mldsa);
    if (leaf_n) {
        memset(leaf_n, 0, leaf_n_len);
        kfree(leaf_n);
    }
    if (leaf_e) {
        memset(leaf_e, 0, leaf_e_len);
        kfree(leaf_e);
    }
    memset(leaf_qx, 0, sizeof(leaf_qx));
    memset(leaf_qy, 0, sizeof(leaf_qy));
    pqc_wipe(shared, sizeof(shared));
    memset(early, 0, sizeof(early));
    memset(derived, 0, sizeof(derived));
    memset(hs_secret, 0, sizeof(hs_secret));
    memset(zeros, 0, sizeof(zeros));
    memset(th, 0, sizeof(th));
    memset(fin_key, 0, sizeof(fin_key));
    memset(cfin_key, 0, sizeof(cfin_key));
    memset(conn->hs_key_tx, 0, sizeof(conn->hs_key_tx));
    memset(conn->hs_key_rx, 0, sizeof(conn->hs_key_rx));
    memset(conn->hs_iv_tx, 0, sizeof(conn->hs_iv_tx));
    memset(conn->hs_iv_rx, 0, sizeof(conn->hs_iv_rx));
    return -1;
}
