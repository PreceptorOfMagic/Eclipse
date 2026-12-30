/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015-2017 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "http.h"
#include "xml.h"
#include "client.h"
#include "errors.h"
#include "priv.h"
#include "logging.h"
#include "file_compat.h"

#include <Limelight.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <mbedtls/md.h>
#include <mbedtls/aes.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/error.h>

#include "uuidstr.h"

#if __WIN32
#include <winsock.h>
#else

#include <arpa/inet.h>

#endif

#include <assert.h>

#include "crypto.h"
#include "set_error.h"
#include "conf.h"

static int load_server_status(GS_CLIENT hnd, PSERVER_DATA server);

static int resolve_ports(GS_CLIENT hnd, const char *address, uint16_t port, uint16_t *https_port);

static bool construct_url(GS_CLIENT, char *url, size_t ulen, bool secure, const char *address, uint16_t port,
                          const char *action, const char *fmt, ...);

static bool append_param(char *url, size_t ulen, const char *param, const char *value_fmt, ...);

static bool append_params_raw(char *url, size_t ulen, const char *params);

static void append_launch_mode_param(char *url, size_t url_len, int width, int height, int fps,
                                     int client_refresh_x100, bool is_gfe);

static uint16_t server_port(const SERVER_DATA *server, bool secure);

static void bytes_to_hex(const unsigned char *in, char *out, size_t len) {
    for (int i = 0; i < len; i++) {
        sprintf(out + i * 2, "%02x", in[i]);
    }
    out[len * 2] = 0;
}

static void hex_to_bytes(const char *in, unsigned char *out, size_t maxlen, size_t *len) {
    static const uint8_t map_table[] = {
            0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0, /* 0x30(0)-0x3F(?) */
            0, 0xA, 0xB, 0xC, 0xD, 0xE, 0xF, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x40(@)-0x4F(O) */
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x50(P)-0x4F(_) */
            0, 0xa, 0xb, 0xc, 0xd, 0xe, 0xf, /* 0x60(`)-0x66(f) */
    };
    size_t inl = strlen(in);
    if (inl % 2) { return; }
    assert (maxlen >= inl / 2);
    for (int count = 0; count < inl; count += 2) {
        char ch1 = in[count], ch2 = in[count + 1];
        if (ch1 < 0x30 || ch1 > 0x66 || ch2 < 0x30 || ch2 > 0x66) { return; }
        out[count / 2] = (map_table[ch1 - 0x30] << 4 | map_table[ch2 - 0x30]) & 0xFF;
    }
    if (len) {
        *len = inl / 2;
    }
}

int gs_unpair(GS_CLIENT hnd, PSERVER_DATA server) {
    int ret = GS_OK;
    char url[4096];
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return GS_OUT_OF_MEMORY;
    }

    construct_url(hnd, url, sizeof(url), false, server->serverInfo.address, server_port(server, false), "unpair", NULL);
    ret = http_request(hnd->http, url, data);
    if (ret != GS_OK) {
        goto cleanup;
    }

    if (xml_status(data->memory, data->size) == GS_ERROR) {
        ret = GS_ERROR;
        goto cleanup;
    }

    ret = GS_OK;
    server->paired = false;

    cleanup:
    http_data_free(data);

    return ret;
}

struct challenge_response_t {
    unsigned char challenge[16];
    unsigned char signature[256];
    unsigned char secret[16];
};

struct pairing_secret_t {
    unsigned char secret[16];
    unsigned char signature[256];
};

int gs_pair(GS_CLIENT hnd, PSERVER_DATA server, const char *pin) {
    mbedtls_md_type_t hash_algo;
    size_t hash_length;
    if (server->serverMajorVersion >= 7) {
        // Gen 7+ uses SHA-256 hashing
        hash_algo = MBEDTLS_MD_SHA256;
        hash_length = 32;
    } else {
        // Prior to Gen 7, SHA-1 is used
        hash_algo = MBEDTLS_MD_SHA1;
        hash_length = 20;
    }
    int ret = GS_OK;
    char *result = NULL;
    char url[5120];
    HTTP_DATA *data = NULL;

    mbedtls_entropy_context entropy;
    mbedtls_entropy_init(&entropy);

    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_ctr_drbg_init(&ctr_drbg);

    mbedtls_aes_context aes_enc, aes_dec;
    mbedtls_aes_init(&aes_enc);
    mbedtls_aes_init(&aes_dec);

    mbedtls_x509_crt server_cert;
    mbedtls_x509_crt_init(&server_cert);

    if ((ret = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, NULL, 0)) != 0) {
        goto cleanup;
    }

    if (server->paired) {
        ret = gs_set_error(GS_WRONG_STATE, "Already paired");
        goto cleanup;
    }

    if (server->currentGame != 0) {
        ret = GS_WRONG_STATE;
        gs_set_error(GS_WRONG_STATE, "The computer is currently in a game. You must close the game before pairing");
        goto cleanup;
    }

    // Generate the salted pin, then create an AES key from them
    struct {
        unsigned char salt[16];
        unsigned char pin[4];
    } salted_pin;
    memcpy(salted_pin.pin, pin, 4);
    mbedtls_ctr_drbg_random(&ctr_drbg, salted_pin.salt, 16);

    char salt_hex[33];
    bytes_to_hex(salted_pin.salt, salt_hex, 16);

    unsigned char aes_key[32];

    hash_data(hash_algo, (unsigned char *) &salted_pin, sizeof(salted_pin), aes_key, NULL);

    // Send the salt and get the server cert. This doesn't have a read timeout
    // because the user must enter the PIN before the server responds
    construct_url(hnd, url, sizeof(url), false, server->serverInfo.address, server_port(server, false), "pair",
                  "devicename=roth&updateState=1&phrase=getservercert&salt=%s&clientcert=%s", salt_hex, hnd->cert_hex);
    data = http_data_alloc();

    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        gs_set_error(ret, "Failed to request pairing. Check connection.");
        goto cleanup;
    }

    if ((ret = xml_status(data->memory, data->size)) != GS_OK) {
        gs_set_error(ret, "Host returned malformed data.");
        goto cleanup;
    } else if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK) {
        gs_set_error(ret, "Host returned incorrect response.");
        goto cleanup;
    }

    if (strcmp(result, "1") != 0) {
        gs_set_error(GS_FAILED, "Pairing was declined.");
        goto cleanup;
    }

    free(result);
    result = NULL;
    // Save this cert for retrieval later
    if ((ret = xml_search(data->memory, data->size, "plaincert", &result)) != GS_OK) {
        // Attempting to pair while another device is pairing will cause GFE
        // to give an empty cert in the response.
        gs_set_error(GS_FAILED, "Failed to parse plaincert");
        goto cleanup;
    }

    if (strlen(result) / 2 > 8191) {
        gs_set_error(GS_FAILED, "Server certificate too big");
        goto cleanup;
    }

    unsigned char server_cert_str[8192];
    size_t plaincert_len = 0;
    hex_to_bytes(result, server_cert_str, sizeof(server_cert_str) - 1, &plaincert_len);
    server_cert_str[plaincert_len] = 0;

    if ((ret = mbedtls_x509_crt_parse(&server_cert, server_cert_str, plaincert_len + 1)) != 0) {
        char errstr[4096];
        mbedtls_strerror(ret, errstr, 4096);
        printf("%s\n", errstr);
        ret = gs_set_error(GS_FAILED, "Failed to parse server cert");
        goto cleanup;
    }

    mbedtls_aes_setkey_enc(&aes_enc, aes_key, 128);
    mbedtls_aes_setkey_dec(&aes_dec, aes_key, 128);

    // Generate a random challenge and encrypt it with our AES key
    unsigned char random_challenge[16];
    mbedtls_ctr_drbg_random(&ctr_drbg, random_challenge, 16);

    unsigned char encrypted_challenge[16];
    if (!crypt_data(&aes_enc, MBEDTLS_AES_ENCRYPT, random_challenge, encrypted_challenge, 16)) {
        ret = gs_set_error(GS_FAILED, "Failed to encrypt random_challenge");
        goto cleanup;
    }

    char encrypted_challenge_hex[33];
    bytes_to_hex(encrypted_challenge, encrypted_challenge_hex, 16);

    // Send the encrypted challenge to the server
    construct_url(hnd, url, sizeof(url), false, server->serverInfo.address, server_port(server, false), "pair",
                  "devicename=roth&updateState=1&clientchallenge=%s", encrypted_challenge_hex);
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    free(result);
    result = NULL;
    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK) {
        goto cleanup;
    }

    if (strcmp(result, "1") != 0) {
        ret = gs_set_error(GS_FAILED, "Failed pairing at stage #2");
        goto cleanup;
    }

    free(result);
    result = NULL;
    // Decode the server's response and subsequent challenge
    if (xml_search(data->memory, data->size, "challengeresponse", &result) != GS_OK) {
        ret = GS_INVALID;
        goto cleanup;
    }

    unsigned char enc_server_challenge_response[128];
    size_t challenge_resp_len;
    hex_to_bytes(result, enc_server_challenge_response, sizeof(enc_server_challenge_response), &challenge_resp_len);

    unsigned char dec_server_challenge_response[128];
    crypt_data(&aes_dec, MBEDTLS_AES_DECRYPT, enc_server_challenge_response, dec_server_challenge_response,
               challenge_resp_len);

    // Using another 16 bytes secret, compute a challenge response hash using the secret, our cert sig, and the challenge
    unsigned char client_secret[16];
    mbedtls_ctr_drbg_random(&ctr_drbg, client_secret, 16);

    struct challenge_response_t challenge_response;
    memcpy(challenge_response.challenge, &dec_server_challenge_response[hash_length],
           sizeof(challenge_response.challenge));

#if MBEDTLS_VERSION_NUMBER >= 0x03020100
    memcpy(challenge_response.signature, hnd->cert.private_sig.p, sizeof(challenge_response.signature));
#else
    memcpy(challenge_response.signature, hnd->cert.sig.p, sizeof(challenge_response.signature));
#endif
    memcpy(challenge_response.secret, client_secret, sizeof(challenge_response.secret));

    unsigned char challenge_response_hash[32];
    memset(challenge_response_hash, 0, sizeof(challenge_response_hash));
    hash_data(hash_algo, (unsigned char *) &challenge_response, sizeof(struct challenge_response_t),
              challenge_response_hash, NULL);

    unsigned char challenge_response_encrypted[32];
    crypt_data(&aes_enc, MBEDTLS_AES_ENCRYPT, challenge_response_hash, challenge_response_encrypted, 32);

    char challenge_response_hex[65];
    bytes_to_hex(challenge_response_encrypted, challenge_response_hex, 32);

    construct_url(hnd, url, sizeof(url), false, server->serverInfo.address, server_port(server, false), "pair",
                  "devicename=rothupdateState=1&serverchallengeresp=%s", challenge_response_hex);
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    free(result);
    result = NULL;
    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK) {
        goto cleanup;
    }

    if (strcmp(result, "1") != 0) {
        ret = gs_set_error(GS_FAILED, "Failed pairing at stage #3");
        goto cleanup;
    }

    free(result);
    result = NULL;
    // Get the server's signed secret
    if (xml_search(data->memory, data->size, "pairingsecret", &result) != GS_OK) {
        ret = GS_INVALID;
        goto cleanup;
    }

    struct pairing_secret_t pairing_secret;
    hex_to_bytes(result, (unsigned char *) &pairing_secret, sizeof(pairing_secret), NULL);

    // Ensure the authenticity of the data
    if (!verifySignature(pairing_secret.secret, sizeof(pairing_secret.secret),
                         pairing_secret.signature, sizeof(pairing_secret.signature), &server_cert)) {
        ret = gs_set_error(GS_FAILED, "MITM attack detected");
        goto cleanup;
    }

    // Ensure the server challenge matched what we expected (aka the PIN was correct)
    struct challenge_response_t expected_response_data;
    memcpy(expected_response_data.challenge, random_challenge, 16);
#if MBEDTLS_VERSION_NUMBER >= 0x03020100
    memcpy(expected_response_data.signature, server_cert.private_sig.p, 256);
#else
    memcpy(expected_response_data.signature, server_cert.sig.p, 256);
#endif
    memcpy(expected_response_data.secret, pairing_secret.secret, 16);

    unsigned char expected_hash[32];
    hash_data(hash_algo, (unsigned char *) &expected_response_data, sizeof(expected_response_data),
              expected_hash, NULL);
    if (memcmp(expected_hash, dec_server_challenge_response, hash_length) != 0) {
        // Probably got the wrong PIN
        ret = gs_set_error(GS_FAILED, "Incorrect PIN");
        goto cleanup;
    }

    // Send the server our signed secret
    struct pairing_secret_t client_pairing_secret;
    memcpy(client_pairing_secret.secret, client_secret, 16);
    size_t s_len = sizeof(client_pairing_secret.signature);
    if (!generateSignature(client_pairing_secret.secret, 16, client_pairing_secret.signature, &s_len,
                           (struct mbedtls_pk_context *) &hnd->pk, &ctr_drbg)) {
        ret = gs_set_error(GS_FAILED, "Failed to sign data");
        goto cleanup;
    }

    char client_pairing_secret_hex[sizeof(client_pairing_secret) * 2 + 1];
    bytes_to_hex((unsigned char *) &client_pairing_secret, client_pairing_secret_hex, sizeof(client_pairing_secret));

    construct_url(hnd, url, sizeof(url), false, server->serverInfo.address, server_port(server, false), "pair",
                  "devicename=roth&updateState=1&clientpairingsecret=%s", client_pairing_secret_hex);
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    free(result);
    result = NULL;
    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK) {
        goto cleanup;
    }

    if (strcmp(result, "1") != 0) {
        ret = gs_set_error(GS_FAILED, "Failed pairing at stage #4");
        goto cleanup;
    }

    // Do the initial challenge (seems neccessary for us to show as paired)
    construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, server_port(server, true), "pair",
                  "devicename=roth&updateState=1&phrase=pairchallenge");
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    free(result);
    result = NULL;
    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search(data->memory, data->size, "paired", &result)) != GS_OK) {
        goto cleanup;
    }

    if (strcmp(result, "1") != 0) {
        ret = gs_set_error(GS_FAILED, "Failed pairing at stage #5");
        goto cleanup;
    }

    server->paired = true;

    cleanup:
    if (ret != GS_OK) {
        gs_unpair(hnd, server);
    }

    if (result != NULL) {
        free(result);
    }

    if (data != NULL) {
        http_data_free(data);
    }

    mbedtls_aes_free(&aes_enc);
    mbedtls_aes_free(&aes_dec);
    mbedtls_entropy_free(&entropy);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_x509_crt_free(&server_cert);

    return ret;
}

int gs_applist(GS_CLIENT hnd, const SERVER_DATA *server, PAPP_LIST *list) {
    int ret = GS_OK;
    char url[4096];
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return gs_set_error(GS_OUT_OF_MEMORY, "Out of memory");
    }

    /* umbraCoop=1: Umbra lists its built-in "Co-op Pane" only to clients that ask (UmbraCaps bit 2), so the
     * co-op screen can resolve it while ordinary Moonlight clients do not see it. Stock hosts ignore it, and
     * the launcher hides the tile itself unless co-op is running there (apps.controller.c). */
    /* A PC just read from the saved list has no HTTPS port yet, and the usual one is wrong for a host on other ports:
     * another host on the same PC then answered "not authorized" and co-op did not start (2026-12-31). */
    uint16_t https_port = server_port(server, true);
    if (https_port == 0 && server->extPort != 0) {
        (void) resolve_ports(hnd, server->serverInfo.address, server->extPort, &https_port);
    }
    construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, https_port, "applist",
                  "umbraCoop=1");
    if (http_request(hnd->http, url, data) != GS_OK) {
        ret = gs_set_error(GS_IO_ERROR, "Failed to get apps list");
    } else if (xml_status(data->memory, data->size) == GS_ERROR) {
        ret = GS_ERROR;
    } else if (xml_applist(data->memory, data->size, list) != GS_OK) {
        ret = GS_INVALID;
    }

    http_data_free(data);
    return ret;
}

static void append_launch_mode_param(char *url, size_t url_len, int width, int height, int fps,
                                     int client_refresh_x100, bool is_gfe) {
    /* Apollo and several Sunshine forks parse the third mode component with atof() and
     * store refresh rate in millihertz (119.88 -> 119880). Sending an integer (120) makes
     * them run at exactly 120 Hz even when clientRefreshRateX100 carries 11988. */
    if (!is_gfe && client_refresh_x100 > 0 && (client_refresh_x100 % 100) != 0) {
        append_param(url, url_len, "mode", "%dx%dx%d.%02d", width, height,
                     client_refresh_x100 / 100, client_refresh_x100 % 100);
    } else {
        append_param(url, url_len, "mode", "%dx%dx%d", width, height, fps);
    }
}

void gs_set_gpu_hevc(GS_CLIENT hnd, bool enabled) { hnd->aurora_gpu_hevc = enabled; }

void gs_set_coop(GS_CLIENT hnd, bool coop, bool tuning) {
    hnd->umbra_coop = coop;
    hnd->umbra_coop_tuning = coop && tuning;
}

void gs_set_virtual_display(GS_CLIENT hnd, bool on) {
    hnd->virtual_display = on;
}

void gs_set_stream_volume(GS_CLIENT hnd, int volume, const char *programs) {
    hnd->volume_set = volume >= 0;
    hnd->volume = volume;
    snprintf(hnd->program_volumes, sizeof(hnd->program_volumes), "%s", programs != NULL ? programs : "");
}

/** Program names are the user's: everything but plain letters, digits and "._-" is percent-encoded. Not through
 *  append_param(), which cuts a value at 255 bytes. */
static void append_program_volumes(char *url, size_t url_len, const char *programs) {
    static const char hex[] = "0123456789ABCDEF";
    char param[sizeof("umbraAppVolumes=") + 3 * sizeof(((GS_CLIENT) 0)->program_volumes)] = "umbraAppVolumes=";
    size_t n = strlen(param);
    for (const unsigned char *p = (const unsigned char *) programs; *p != '\0'; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            *p == '.' || *p == '_' || *p == '-') {
            param[n++] = (char) *p;
        } else {
            param[n++] = '%';
            param[n++] = hex[*p >> 4];
            param[n++] = hex[*p & 15];
        }
    }
    param[n] = '\0';
    if (!append_params_raw(url, url_len, param)) {
        commons_log_warn("GameStream", "Program volumes left out: the launch URL is full");
    }
}

void gs_set_host_monitor_off(GS_CLIENT hnd, bool off) {
    hnd->umbra_monitor_off = off;
}

void gs_set_wired_pin(GS_CLIENT hnd, const char *wired_mac, const char *own_macs, const char *own_ips) {
    const bool on = wired_mac != NULL && wired_mac[0] != '\0';
    snprintf(hnd->wired_mac, sizeof(hnd->wired_mac), "%s", on ? wired_mac : "");
    snprintf(hnd->own_macs, sizeof(hnd->own_macs), "%s", on && own_macs != NULL ? own_macs : "");
    snprintf(hnd->own_ips, sizeof(hnd->own_ips), "%s", on && own_ips != NULL ? own_ips : "");
}

int gs_start_app(GS_CLIENT hnd, PSERVER_DATA server, STREAM_CONFIGURATION *config, int appId, bool is_gfe, bool sops,
                 bool localaudio, int gamepad_mask, const char* surround_params) {
    int ret = GS_OK;
    char *result = NULL;
    HTTP_DATA *data = NULL;

    mbedtls_entropy_context entropy;
    mbedtls_entropy_init(&entropy);

    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_ctr_drbg_init(&ctr_drbg);

    if ((ret = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, NULL, 0)) != 0) {
        goto cleanup;
    }

    PDISPLAY_MODE mode = server->modes;
    bool correct_mode = false;
    while (mode != NULL) {
        if (mode->width == config->width && mode->height == config->height) {
            if (mode->refresh == config->fps) {
                correct_mode = true;
            }
        }

        mode = mode->next;
    }

    if (!correct_mode && !server->unsupported) {
        return gs_set_error(GS_NOT_SUPPORTED_MODE, "Selected mode is not supported by the host");
    }

    if (config->height >= 2160 && !server->supports4K) {
        return gs_set_error(GS_NOT_SUPPORTED_4K, "Host doesn't support 4K");
    }

    mbedtls_ctr_drbg_random(&ctr_drbg, (unsigned char *) config->remoteInputAesKey, 16);
    memset(config->remoteInputAesIv, 0, 16);
    mbedtls_ctr_drbg_random(&ctr_drbg, (unsigned char *) config->remoteInputAesIv, 4);
    uint32_t rikeyid = 0;
    memcpy(&rikeyid, config->remoteInputAesIv, 4);
    rikeyid = htonl(rikeyid);

    char url[4096];
    char rikey_hex[33];
    bytes_to_hex((unsigned char *) config->remoteInputAesKey, rikey_hex, 16);

    data = http_data_alloc();
    /* Resume only when reconnecting to the same app already running on the host.
     * Switching apps (e.g. game -> Desktop) must use launch, not resume. */
    bool reconnect_same_app = server->currentGame != 0 && server->currentGame == appId;

    if (reconnect_same_app) {
        gs_set_timeout(hnd, 120);
    } else {
        /* A NEW LAUNCH MAY TAKE LONG TO ANSWER: the host makes its virtual display, runs prep commands and starts
         * the app before it replies. 30 s cut that off, and co-op waits up to 60 s for its second PC
         * (COOP_SECONDARY_READY_TIMEOUT_MS, with a "still connecting" prompt at 20 s): MEASURED 2026-11-14 (Linux
         * Flatpak, VEGA's launch held 28 s by a prep command) the second PC's /launch ended at 31.0 s with
         * "cURL error: Timeout was reached" while the prompt still said 39 s were left. The connect stays at
         * 30 s, so an unreachable host still fails as fast; only the wait for the reply is 120 s, as a resume's. */
        gs_set_timeout(hnd, 30);
        http_set_stall_timeout(hnd->http, 120);
    }

    // Using an FPS value over 60 causes SOPS to default to 720p60,
    // so force it to 0 to ensure the correct resolution is set. We
    // used to use 60 here but that locked the frame rate to 60 FPS
    // on GFE 3.20.3.
    int fps = is_gfe && config->fps > 60 ? 0 : config->fps;

    int surround_info = SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(config->audioConfiguration);
    const char *action = reconnect_same_app ? "resume" : "launch";
    if (config->clientRefreshRateX100 > 0) {
        if (!is_gfe && (config->clientRefreshRateX100 % 100) != 0) {
            commons_log_info("GameStream",
                             "App %d via %s (host currentGame=%d, mode=%dx%dx%d.%02d, clientRefreshRateX100=%d)",
                             appId, action, server->currentGame, config->width, config->height,
                             config->clientRefreshRateX100 / 100, config->clientRefreshRateX100 % 100,
                             config->clientRefreshRateX100);
        } else {
            commons_log_info("GameStream",
                             "App %d via %s (host currentGame=%d, mode=%dx%dx%d, clientRefreshRateX100=%d)",
                             appId, action, server->currentGame, config->width, config->height, fps,
                             config->clientRefreshRateX100);
        }
    } else {
        commons_log_info("GameStream", "App %d via %s (host currentGame=%d, mode=%dx%dx%d)",
                         appId, action, server->currentGame, config->width, config->height, fps);
    }
    construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, server_port(server, true), action,
                  "appid=%d", appId);

    append_launch_mode_param(url, sizeof(url), config->width, config->height, fps,
                             config->clientRefreshRateX100, is_gfe);
    /* Send precise fractional refresh rate (Hz * 100) so Sunshine forks that read this parameter
     * can configure their virtual display at the actual rate (e.g. 11988 = 119.88 Hz). The integer
     * `mode` FPS above stays as a fallback for hosts that don't recognize this hint. */
    if (!is_gfe && config->clientRefreshRateX100 > 0) {
        append_param(url, sizeof(url), "clientRefreshRateX100", "%d", config->clientRefreshRateX100);
        /* Many Sunshine virtual-display drivers work in millihertz; provide that form too. */
        append_param(url, sizeof(url), "displayRefreshRateMillihertz", "%d",
                     config->clientRefreshRateX100 * 10);
    }
    if (hnd->aurora_gpu_hevc) append_param(url, sizeof(url), "auroraGpuHevc", "1");
    if (hnd->umbra_coop) append_param(url, sizeof(url), "umbraCoop", "%d", hnd->umbra_coop_tuning ? 1 : 0);
    if (hnd->virtual_display) append_param(url, sizeof(url), "virtualDisplay", "1");
    if (hnd->volume_set) append_param(url, sizeof(url), "umbraVolume", "%d", hnd->volume);
    if (hnd->program_volumes[0] != '\0') append_program_volumes(url, sizeof(url), hnd->program_volumes);
    if (hnd->umbra_monitor_off) append_param(url, sizeof(url), "umbraMonitorOff", "1");
    if (hnd->wired_mac[0] != '\0') {
        append_param(url, sizeof(url), "auroraWiredMac", "%s", hnd->wired_mac);
        append_param(url, sizeof(url), "auroraOwnMacs", "%s", hnd->own_macs);
        append_param(url, sizeof(url), "auroraOwnIps", "%s", hnd->own_ips);
    }
    append_param(url, sizeof(url), "additionalStates", "1");
    append_param(url, sizeof(url), "sops", "%d", sops);
    append_param(url, sizeof(url), "rikey", "%s", rikey_hex);
    append_param(url, sizeof(url), "rikeyid", "%d", rikeyid);
    append_param(url, sizeof(url), "surroundAudioInfo", "%d", surround_info);
    if (surround_params) {
        append_param(url, sizeof(url), "surroundParams", surround_params);
    }
    append_param(url, sizeof(url), "continuousAudio", "1");
    if (!reconnect_same_app || !is_gfe) {
        if (config->supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) {
            append_param(url, sizeof(url), "hdrMode", "1");
            append_param(url, sizeof(url), "clientHdrCapVersion", "0");
            append_param(url, sizeof(url), "clientHdrCapSupportedFlagsInUint32", "0");
            append_param(url, sizeof(url), "clientHdrCapMetaDataId", "NV_STATIC_METADATA_TYPE_1");
            append_param(url, sizeof(url), "clientHdrCapDisplayData", "0x0x0x0x0x0x0x0x0x0x0");
        }
        append_param(url, sizeof(url), "localAudioPlayMode", "%d", localaudio);
        append_param(url, sizeof(url), "remoteControllersBitmap", "%d", gamepad_mask);
        append_param(url, sizeof(url), "gcmap", "%d", gamepad_mask);
    }
    if (!is_gfe) {
        append_params_raw(url, sizeof(url), LiGetLaunchUrlQueryParameters());
    }

    if ((ret = http_request(hnd->http, url, data)) == GS_OK) {
        server->currentGame = appId;
    } else {
        goto cleanup;
    }

    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search_ex(data->memory, data->size, "gamesession", true, &result)) != GS_OK &&
        (ret = xml_search_ex(data->memory, data->size, "resume", true, &result)) != GS_OK) {
        goto cleanup;
    }

    if (strcmp(result, "0") == 0) {
        ret = gs_set_error(GS_FAILED, "App start request failed");
        goto cleanup;
    }

    if (hnd->aurora_gpu_hevc) {
        char *ack = NULL;
        const int status = xml_search_ex(data->memory, data->size, "auroraGpuHevc", true, &ack);
        const bool accepted = status == GS_OK && ack != NULL && strcmp(ack, "1") == 0;
        free(ack);
        if (!accepted) {
            ret = gs_set_error(GS_FAILED, "Host did not accept the experimental GPU HEVC encoder; refusing vendor fallback");
            goto cleanup;
        }
    }
    if (xml_search_ex(data->memory, data->size, "sessionUrl0", true, &result) == GS_OK) {
        server->serverInfo.rtspSessionUrl = result;
        result = NULL;
    }

    cleanup:
    if (result != NULL) {
        free(result);
    }

    if (data != NULL) {
        http_data_free(data);
    }

    mbedtls_ctr_drbg_free(&ctr_drbg);
    return ret;
}

int gs_quit_app(GS_CLIENT hnd, PSERVER_DATA server) {
    int ret = GS_OK;
    char url[4096];
    char *result = NULL;
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return gs_set_error(GS_OUT_OF_MEMORY, "Out of memory");
    }

    construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, server_port(server, true), "cancel", NULL);
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    if ((ret = xml_status(data->memory, data->size) != GS_OK)) {
        goto cleanup;
    }
    if ((ret = xml_search(data->memory, data->size, "cancel", &result)) != GS_OK) {
        goto cleanup;
    }

    assert(result != NULL);
    if (strcmp(result, "0") == 0) {
        ret = gs_set_error(GS_FAILED, "App quit request failed");
        goto cleanup;
    }
    if (ret == GS_OK) {
        server->currentGame = 0;
    }

    cleanup:
    if (result != NULL) {
        free(result);
    }

    http_data_free(data);
    return ret;
}

/** GET one of Umbra's plain-text resources. */
static int get_host_text(GS_CLIENT hnd, const SERVER_DATA *server, const char *resource, const char *query,
                         char **text) {
    *text = NULL;
    char url[4096];
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return gs_set_error(GS_OUT_OF_MEMORY, "Out of memory");
    }
    int ret = GS_OK;
    if (!construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, server_port(server, true),
                       resource, "%s", query)) {
        ret = gs_set_error(GS_FAILED, "Failed to build the host URL");
    } else if ((ret = http_request(hnd->http, url, data)) == GS_OK) {
        char *copy = malloc(data->size + 1);
        if (copy == NULL) {
            ret = gs_set_error(GS_OUT_OF_MEMORY, "Out of memory");
        } else {
            memcpy(copy, data->memory, data->size);
            copy[data->size] = '\0';
            *text = copy;
        }
    }
    http_data_free(data);
    return ret;
}

int gs_get_host_log(GS_CLIENT hnd, const SERVER_DATA *server, int max_bytes, char **text) {
    char query[32];
    snprintf(query, sizeof(query), "bytes=%d", max_bytes);
    return get_host_text(hnd, server, "umbralog", query, text);
}

int gs_get_host_volumes(GS_CLIENT hnd, const SERVER_DATA *server, char **text) {
    return get_host_text(hnd, server, "umbravolume", "v=1", text);
}

int gs_download_cover(GS_CLIENT hnd, const SERVER_DATA *server, int appid, const char *path) {
    int ret = GS_OK;
    char url[4096];
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return GS_OUT_OF_MEMORY;
    }

    construct_url(hnd, url, sizeof(url), true, server->serverInfo.address, server_port(server, true), "appasset",
                  "appid=%d&AssetType=2&AssetIdx=0", appid);
    ret = http_request(hnd->http, url, data);
    if (ret != GS_OK) {
        goto cleanup;
    }

    FILE *f = gs_fopen_utf8(path, "wb");
    if (f == NULL) {
        ret = gs_set_error(GS_IO_ERROR, "Failed to download cover");
        goto cleanup;
    }

    fwrite(data->memory, data->size, 1, f);
    fflush(f);
    fclose(f);

    cleanup:
    http_data_free(data);
    return ret;
}

GS_CLIENT gs_new(const char *keydir) {
    struct GS_CLIENT_T *hnd = malloc(sizeof(struct GS_CLIENT_T));
    memset(hnd, 0, sizeof(struct GS_CLIENT_T));
    if (gs_conf_load(hnd, keydir) != GS_OK) {
        free(hnd);
        return NULL;
    }

    HTTP *http = http_create(keydir);
    if (http == NULL) {
        free(hnd);
        return NULL;
    }
    hnd->http = http;
    gs_set_timeout(hnd, 5);
    return hnd;
}

void gs_destroy(GS_CLIENT hnd) {
    mbedtls_pk_free(&hnd->pk);
    mbedtls_x509_crt_free(&hnd->cert);
    http_destroy(hnd->http);
    free((void *) hnd);
}

void gs_set_timeout(GS_CLIENT hnd, int timeout_secs) {
    http_set_timeout(hnd->http, timeout_secs);
}

int gs_get_status(GS_CLIENT hnd, PSERVER_DATA server, const char *address, uint16_t port, bool unsupported) {
    LiInitializeServerInformation(&server->serverInfo);
    server->serverInfo.address = address;
    server->extPort = port;
    server->unsupported = unsupported;
    return load_server_status(hnd, server);
}

static int load_server_status(GS_CLIENT hnd, PSERVER_DATA server) {
    int ret = GS_OK;
    if (server->extPort != 0 && server->httpsPort == 0) {
        ret = resolve_ports(hnd, server->serverInfo.address, server->extPort, &server->httpsPort);
    }
    if (ret != GS_OK) {
        return ret;
    }

    char url[4096];
    int i = 0;
    do {
        char *pairedText = NULL;
        char *currentGameText = NULL;
        char *stateText = NULL;
        char *serverCodecModeSupportText = NULL;
        char *httpsPortText = NULL;
        char *externalPortText = NULL;
        char *sessionLockedText = NULL;
        char *coopProfileCapsText = NULL;
        char *umbraCapsText = NULL;

        ret = GS_INVALID;

        // Modern GFE versions don't allow serverinfo to be fetched over HTTPS if the client
        // is not already paired. Since we can't pair without knowing the server version, we
        // make another request over HTTP if the HTTPS request fails. We can't just use HTTP
        // for everything because it doesn't accurately tell us if we're paired.
        bool secure = i == 0;
        construct_url(hnd, url, sizeof(url), secure, server->serverInfo.address, server_port(server, secure),
                      "serverinfo", NULL);

        HTTP_DATA *data = http_data_alloc();
        if (data == NULL) {
            ret = GS_OUT_OF_MEMORY;
            goto cleanup;
        }
        if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
            if (i == 0 && ret == GS_FAILED) {
                ret = GS_ERROR;
            } else {
                ret = GS_IO_ERROR;
            }
            goto cleanup;
        }

        if (xml_status(data->memory, data->size) == GS_ERROR) {
            ret = GS_ERROR;
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "uniqueid", (char **) &server->uuid) != GS_OK) {
            goto cleanup;
        }
        if (xml_search(data->memory, data->size, "mac", (char **) &server->mac) != GS_OK) {
            goto cleanup;
        }
        if (xml_search(data->memory, data->size, "hostname", (char **) &server->hostname) != GS_OK) {
            server->hostname = strdup(server->serverInfo.address);
        }

        if (xml_search(data->memory, data->size, "currentgame", &currentGameText) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "PairStatus", &pairedText) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "appversion", (char **) &server->serverInfo.serverInfoAppVersion) !=
            GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "state", &stateText) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "ServerCodecModeSupport", &serverCodecModeSupportText) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "gputype", (char **) &server->gpuType) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "GsVersion", (char **) &server->gsVersion) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "GfeVersion", (char **) &server->serverInfo.serverInfoGfeVersion) !=
            GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "HttpsPort", &httpsPortText) != GS_OK) {
            goto cleanup;
        }

        if (xml_search(data->memory, data->size, "ExternalPort", &externalPortText) != GS_OK) {
            goto cleanup;
        }

        /* OPTIONAL, AND IT HAS TO STAY OPTIONAL. Only our Apollo emits SessionLocked, and
         * even there only over HTTPS -- the unpaired HTTP probe above does not carry it.
         * Every other field here treats absence as fatal (`goto cleanup`), which for this
         * one would refuse to talk to stock Sunshine and to our own hosts before they are
         * paired. xml_search() with required=false hands back an empty string rather than
         * an error when the node is missing, so absence lands on "not locked" below. */
        if (xml_search(data->memory, data->size, "SessionLocked", &sessionLockedText) != GS_OK) {
            sessionLockedText = NULL;
        }

        /* OPTIONAL FOR THE SAME REASON SessionLocked IS: only our Apollo emits these, only
         * over HTTPS, and a stock Sunshine host must keep working. Absence lands on
         * encoderVendorKnown = false below, which means "we are guessing", not "no GPU".
         *
         * Freed before assignment because this whole block can run TWICE -- the HTTP
         * retry below re-enters it -- and the second pass would otherwise drop the first
         * pass's allocation on the floor. */
        if (server->encoderVendor != NULL) {
            free((void *) server->encoderVendor);
            server->encoderVendor = NULL;
        }
        if (xml_search(data->memory, data->size, "EncoderVendor", (char **) &server->encoderVendor) != GS_OK) {
            server->encoderVendor = NULL;
        }
        if (xml_search(data->memory, data->size, "CoopProfileCaps", &coopProfileCapsText) != GS_OK) {
            coopProfileCapsText = NULL;
        }
        if (xml_search(data->memory, data->size, "UmbraCaps", &umbraCapsText) != GS_OK) {
            umbraCapsText = NULL;
        }

        if (server->cableAddress != NULL) {
            free((void *) server->cableAddress);
            server->cableAddress = NULL;
        }
        if (xml_search(data->memory, data->size, "CableAddress", (char **) &server->cableAddress) != GS_OK) {
            server->cableAddress = NULL;
        }
        if (server->cableAddress != NULL && server->cableAddress[0] == '\0') {
            free((void *) server->cableAddress);
            server->cableAddress = NULL;
        }

        if (xml_modelist(data->memory, data->size, &server->modes) != GS_OK) {
            goto cleanup;
        }

        // These fields are present on all version of GFE that this client supports
        if (!strlen(currentGameText) || !strlen(pairedText) || !strlen(server->serverInfo.serverInfoAppVersion) ||
            !strlen(stateText)) {
            goto cleanup;
        }

        int serverCodecModeSupport = serverCodecModeSupportText == NULL ? 0 :
                                     (int) strtol(serverCodecModeSupportText, NULL, 0);

        server->paired = pairedText != NULL && strcmp(pairedText, "1") == 0;
        /* KNOWN is recorded separately from the VALUE, because "this host says it is not
         * locked" and "this host cannot tell us" are different facts that used to collapse
         * into the same false. They call for different behaviour: the first is an answer
         * to trust, the second is silence from an Apollo too old to have the patch. */
        server->sessionLockedKnown = sessionLockedText != NULL && sessionLockedText[0] != '\0';
        server->sessionLocked = sessionLockedText != NULL && strcmp(sessionLockedText, "1") == 0;
        /* KNOWN means the host named an encoder, not merely that the tag was present. */
        server->encoderVendorKnown = server->encoderVendor != NULL && server->encoderVendor[0] != '\0';
        server->coopProfileCaps = coopProfileCapsText == NULL ? 0 : (int) strtol(coopProfileCapsText, NULL, 0);
        server->umbraCapsKnown = umbraCapsText != NULL;
        server->umbraCaps = umbraCapsText == NULL ? 0 : (int) strtol(umbraCapsText, NULL, 0);
        server->currentGame = currentGameText == NULL ? 0 : (int) strtol(currentGameText, NULL, 0);
        server->codecModeSupport = serverCodecModeSupport;
        server->supports4K = serverCodecModeSupport != 0;
        server->supportsHdr = serverCodecModeSupport & 0x200;
        server->serverMajorVersion = (int) strtol(server->serverInfo.serverInfoAppVersion, NULL, 0);
        // Real Nvidia host software (GeForce Experience and RTX Experience) both use the 'Mjolnir'
        // codename in the state field and no version of Sunshine does. We can use this to bypass
        // some assumptions about Nvidia hardware that don't apply to Sunshine hosts.
        server->isGfe = strstr(stateText, "MJOLNIR") != NULL;
        server->httpsPort = httpsPortText == NULL ? 0 : (int) strtol(httpsPortText, NULL, 0);
        server->extPort = externalPortText == NULL ? 0 : (int) strtol(externalPortText, NULL, 0);

        if (strstr(stateText, "_SERVER_BUSY") == NULL) {
            // After GFE 2.8, current game remains set even after streaming
            // has ended. We emulate the old behavior by forcing it to zero
            // if streaming is not active.
            server->currentGame = 0;
        }
        ret = GS_OK;

        cleanup:
        if (data != NULL) {
            http_data_free(data);
        }

        if (pairedText != NULL) {
            free(pairedText);
        }

        if (currentGameText != NULL) {
            free(currentGameText);
        }

        if (stateText != NULL) {
            free(stateText);
        }

        if (serverCodecModeSupportText != NULL) {
            free(serverCodecModeSupportText);
        }

        if (sessionLockedText != NULL) {
            free(sessionLockedText);
        }

        if (umbraCapsText != NULL) {
            free(umbraCapsText);
        }
        if (coopProfileCapsText != NULL) {
            free(coopProfileCapsText);
        }

        i++;
    } while (ret == GS_ERROR && i < 2);

    if (ret == GS_OK && !server->unsupported) {
        if (server->serverMajorVersion > MAX_SUPPORTED_GFE_VERSION) {
            ret = gs_set_error(GS_UNSUPPORTED_VERSION, "Ensure you're running the latest version of Moonlight "
                                                       "or downgrade GeForce Experience and try again");
        } else if (server->serverMajorVersion < MIN_SUPPORTED_GFE_VERSION) {
            ret = gs_set_error(GS_UNSUPPORTED_VERSION, "Moonlight requires a newer version of GeForce Experience. "
                                                       "Please upgrade GFE on your PC and try again.");
        }
    }

    return ret;
}

static int resolve_ports(GS_CLIENT hnd, const char *address, uint16_t port, uint16_t *https_port) {
    int ret = GS_OK;
    char url[4096];
    HTTP_DATA *data = http_data_alloc();
    if (data == NULL) {
        return GS_OUT_OF_MEMORY;
    }

    construct_url(hnd, url, sizeof(url), false, address, port, "serverinfo", NULL);
    if ((ret = http_request(hnd->http, url, data)) != GS_OK) {
        goto cleanup;
    }

    if (xml_status(data->memory, data->size) == GS_ERROR) {
        ret = GS_ERROR;
        goto cleanup;
    }

    char *httpsPortText = NULL;
    if (xml_search(data->memory, data->size, "HttpsPort", &httpsPortText) != GS_OK) {
        ret = GS_INVALID;
        goto cleanup;
    }

    *https_port = (uint16_t) strtol(httpsPortText, NULL, 0);

    cleanup:
    http_data_free(data);
    return ret;
}

static bool construct_url(GS_CLIENT hnd, char *url, size_t ulen, bool secure, const char *address, uint16_t port,
                          const char *action, const char *fmt, ...) {
    uuidstr_t uuid;
    if (!uuidstr_random(&uuid)) {
        return false;
    }
    if (port == 0) {
        port = secure ? 47984 : 47989;
    }
    char *const proto = secure ? "https" : "http";
    size_t w_len = snprintf(url, ulen, "%s://", proto);
    bool is_ipv6 = strchr(address, ':') != NULL;
    if (is_ipv6) {
        w_len += snprintf(url + w_len, ulen - w_len, "[%s]", address);
    } else {
        w_len += snprintf(url + w_len, ulen - w_len, "%s", address);
    }
    w_len += snprintf(url + w_len, ulen - w_len, ":%u/%s?uniqueid=%s&uuid=%.*s", port, action, hnd->unique_id, 36,
                      uuid.data);
    if (fmt) {
        char params[4096];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(params, 4096, fmt, ap);
        va_end(ap);
        snprintf(url + w_len, ulen - w_len, "&%s", params);
    }
    return true;
}

static bool append_param(char *url, size_t ulen, const char *param, const char *value_fmt, ...) {
    char value[256];
    va_list ap;
    va_start(ap, value_fmt);
    vsnprintf(value, 256, value_fmt, ap);
    va_end(ap);

    size_t plen = strlen(param);
    size_t vlen = strlen(value);
    char *p = url + strlen(url);
    size_t append_len = plen + vlen + 3 /* "&param=value\0" */;
    if ((p - url) + append_len > ulen) {
        return false;
    }
    *p++ = '&';
    /* NOT stpncpy: it is a GNU extension and MinGW does not have it. Both lengths are known
     * exactly here and the bound was checked above, so a copy-and-advance is the same thing
     * without the portability problem. */
    memcpy(p, param, plen);
    p += plen;
    *p++ = '=';
    memcpy(p, value, vlen);
    p += vlen;
    *p = '\0';
    return true;
}

static bool append_params_raw(char *url, size_t ulen, const char *params) {
    char *p = url + strlen(url);
    if (params[0] == '&') {
        params++;
    }
    size_t plen = strlen(params);
    size_t append_len = plen + 2 /* "&params\0" */;
    if ((p - url) + append_len > ulen) {
        return false;
    }
    *p++ = '&';
    /* Same reason as above: stpncpy is a GNU extension MinGW does not provide. */
    memcpy(p, params, plen);
    p += plen;
    *p = '\0';
    return true;
}

static uint16_t server_port(const SERVER_DATA *server, bool secure) {
    return secure ? server->httpsPort : server->extPort;
}
