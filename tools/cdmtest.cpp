/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * cdmtest - the CDM host (src/app/cdm.cpp) with a Widevine library like the one of webOS 4, on the PC.
 *
 * The library is part of this program: version 8 of the interface with the function table of
 * webOS 4.4 (third_party/cdm). dlopen() and access() are replaced, so that cdm.cpp finds it
 * instead of the TV's. Nothing is decrypted, the module only writes down what it is called with,
 * and marks the samples that the TV's library would return ready to play.
 *
 *   c++ -std=c++17 -O2 -Wall -Wextra -rdynamic -Wl,--wrap=dlopen,--wrap=access,--wrap=mkdir -Isrc/app -Isrc/core \
 *       -Ithird_party/cdm tools/cdmtest.cpp src/app/cdm.cpp -ldl -lpthread -o cdmtest && ./cdmtest
 */
#include "cdm.h"

#include "content_decryption_module_8.h"
extern "C" {
#include "log.h"
}

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <vector>

static int failed, checks;

static void check(const char *what, bool ok) {
    checks++;
    if (!ok) failed++, printf("FAILED %s\n", what);
}

extern "C" {
void mt_log(const char *fmt, ...) {
    if (!getenv("CDMTEST_LOG")) return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}
int64_t mt_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
}

/* ---------------- The TV: which of the two libraries it has ---------------- */

static bool has_new, has_old;

static bool present(const char *path) {
    return (has_new && !strcmp(path, "/usr/lib/libwidevine-wrapper.so")) ||
           (has_old && !strcmp(path, "/usr/lib/libwvcdm_shared.so"));
}

extern "C" {
void *__real_dlopen(const char *path, int flags);
void *__wrap_dlopen(const char *path, int flags) { return present(path) ? __real_dlopen(nullptr, flags) : nullptr; }
int __wrap_access(const char *path, int) { return present(path) ? 0 : -1; }
int __wrap_mkdir(const char *, mode_t) { return 0; }
}

/* ---------------- The library ---------------- */

static const char SID[] = "ksid1", KEY[] = "0123456789abcdef", URL[] = "https://licence.example/";
static int inits, destroyed, decrypts, context;
static std::atomic<int> timers, protections, challenges;
static cdm::InputBuffer_8 last;
static uint8_t last_iv[16];
static std::vector<cdm::SubsampleEntry> last_subs;

namespace wvcdm {

class WvContentDecryptionModule_8 : public cdm::ContentDecryptionModule_8 {
public:
    explicit WvContentDecryptionModule_8(cdm::Host_8 *h) : host(h) {}

    void Initialize(bool identifier, bool state) override {
        check("no identifier and no stored state", !identifier && !state);
    }
    void SetServerCertificate(uint32_t id, const uint8_t *, uint32_t) override { host->OnResolvePromise(id); }
    void CreateSessionAndGenerateRequest(uint32_t id, cdm::SessionType, cdm::InitDataType, const uint8_t *d,
                                         uint32_t n) override {
        if (n < 4) {
            host->OnRejectPromise(id, cdm::kInvalidAccessError_8, 7, "too short", 9);
            return;
        }
        host->OnResolveNewSessionPromise(id, SID, strlen(SID));
        host->OnSessionMessage(SID, strlen(SID), cdm::kLicenseRequest, (const char *) d, n, URL, strlen(URL));
    }
    void LoadSession(uint32_t id, cdm::SessionType, const char *, uint32_t) override {
        host->OnResolveNewSessionPromise(id, nullptr, 0);
    }
    void UpdateSession(uint32_t id, const char *sid, uint32_t sidn, const uint8_t *, uint32_t) override {
        cdm::KeyInformation k = {};
        k.key_id = (const uint8_t *) KEY;
        k.key_id_size = 16;
        k.status = cdm::kUsable;
        host->OnSessionKeysChange(sid, sidn, true, &k, 1);
        host->OnResolvePromise(id);
        host->SetTimer(10, &context);
        host->QueryOutputProtectionStatus();
        host->SendPlatformChallenge("s", 1, "c", 1);
    }
    void CloseSession(uint32_t id, const char *sid, uint32_t n) override {
        host->OnSessionClosed(sid, n);
        host->OnResolvePromise(id);
    }
    void RemoveSession(uint32_t id, const char *, uint32_t) override { host->OnResolvePromise(id); }
    void TimerExpired(void *c) override { timers += c == &context; }

    /* the TV's library calls the type InputBuffer, and cdm.cpp looks for that name */
    cdm::Status Decrypt(const cdm::InputBuffer_8 &in, cdm::DecryptedBlock *out) override
        asm("_ZN5wvcdm27WvContentDecryptionModule_87DecryptERKN3cdm11InputBufferEPNS1_14DecryptedBlockE");

    void WebosReserved1() override { wrong(); }
    void Decoder1() override { wrong(); }
    void Decoder2() override { wrong(); }
    void Decoder3() override { wrong(); }
    void Decoder4() override { wrong(); }
    void Decoder5() override { wrong(); }
    void Decoder6() override { wrong(); }
    void OnPlatformChallengeResponse(const cdm::PlatformChallengeResponse &) override { challenges++; }
    void OnQueryOutputProtectionStatus(cdm::QueryResult r, uint32_t link, uint32_t protection) override;
    void WebosReserved2() override { wrong(); }
    void Destroy() override;

private:
    ~WvContentDecryptionModule_8() override {}
    void wrong() { check("only the known entries of the table are called", false); }
    cdm::Host_8 *host;
};

cdm::Status WvContentDecryptionModule_8::Decrypt(const cdm::InputBuffer_8 &in, cdm::DecryptedBlock *out) {
    decrypts++;
    last = in;
    memcpy(last_iv, in.iv, sizeof(last_iv)); /* like the TV's library, whatever iv_size says */
    last_subs.assign(in.subsamples, in.subsamples + in.num_subsamples);
    if (in.key_id_size != 16 || memcmp(in.key_id, KEY, 16)) return cdm::kNoKey;
    /* the picture as it came, behind metadata for the secure path; sound without them, ready to play */
    const uint32_t head = in.is_video ? 4 : 0;
    cdm::Buffer *b = host->Allocate(in.data_size + head);
    memcpy(b->Data(), "ibpi", head);
    for (uint32_t i = 0; i < in.data_size; i++) b->Data()[head + i] = in.is_video ? in.data[i] : (uint8_t) ~in.data[i];
    b->SetSize(in.data_size + head);
    out->SetDecryptedBuffer(b);
    out->SetTimestamp(in.timestamp);
    return cdm::kSuccess;
}

void WvContentDecryptionModule_8::OnQueryOutputProtectionStatus(cdm::QueryResult r, uint32_t link, uint32_t) {
    protections += r == cdm::kQuerySucceeded && link == cdm::kLinkTypeInternal;
}

void WvContentDecryptionModule_8::Destroy() {
    destroyed++;
    delete this;
}

} // namespace wvcdm

static bool other_table, refuse;
static std::vector<int> refused; /* the versions it does not have */

extern "C" {
void InitializeCdmModule() { inits++; }
void InitializeCdmModule_10() {}
const char *GetCdmVersion() { return "test"; }
void *CreateCdmInstance(int version, const char *system, uint32_t n, void *(*get_host)(int, void *), void *user) {
    if (version != 8 || refuse) {
        refused.push_back(version);
        return nullptr;
    }
    check("asks for Widevine", std::string(system, n) == "com.widevine.alpha");
    auto *h = static_cast<cdm::Host_8 *>(get_host(cdm::Host_8::kVersion, user));
    check("has a host of version 8", h != nullptr);
    cdm::ContentDecryptionModule_8 *m = new wvcdm::WvContentDecryptionModule_8(h);
    if (!other_table) return m;
    /* the table of Chromium 53: without the two entries that webOS 4 has in addition */
    static void *table[18];
    static void **object = table;
    void **t = *(void ***) m;
    for (int i = 0, slot = 0; slot < 20; slot++)
        if (slot != 9 && slot != 18) table[i++] = t[slot];
    m->Destroy();
    destroyed = 0;
    return &object;
}
}

/* ---------------- What the page gets to see ---------------- */

static std::string message;
static int keys_usable, closed;

static void on_message(void *, const char *sid, int type, const uint8_t *d, uint32_t n) {
    check("licence request", !strcmp(sid, SID) && type == 0);
    message.assign((const char *) d, n);
}
static void on_keys(void *, const char *, const cdm_key *k, int n) {
    keys_usable = n == 1 && k[0].status == CDM_KEY_USABLE && k[0].len == 16;
}
static void on_closed(void *, const char *sid) { closed += !strcmp(sid, SID); }
static const cdm_events events = {on_message, on_keys, on_closed};

static const uint8_t DATA[] = "a sample of the video";
static const uint32_t SUBS[] = {5, 16, 0, 1};

/* returns cdm::Status, and checks what came out */
static int decrypt(tvf_cdm *c, int video, cdm_sample s) {
    uint8_t *out = nullptr;
    uint32_t n = 0;
    int r = cdm_decrypt(c, video, &s, DATA, sizeof(DATA), &out, &n);
    const uint32_t head = video ? 4 : 0;
    bool same = r == 0 && n == sizeof(DATA) + head && !memcmp(out, "ibpi", head);
    for (uint32_t i = 0; same && i < sizeof(DATA); i++) same = out[head + i] == (video ? DATA[i] : (uint8_t) ~DATA[i]);
    if (r == 0) check(video ? "the sample comes back as it was" : "the sample comes back ready to play", same);
    free(out);
    return r;
}

static void old_library() {
    char err[200] = "", sid[64] = "";
    has_old = true;
    check("Widevine is there", cdm_supported("com.widevine.alpha") == 1);
    check("metadata of webOS 4", cdm_svp_version("com.widevine.alpha") == 30);
    tvf_cdm *c = cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err));
    check("opens", c && inits == 1 && refused.empty());
    if (!c) return;
    check("certificate", cdm_set_certificate(c, DATA, 4, err, sizeof(err)) == 0);
    check("bad init data is refused", cdm_create_session(c, 0, "cenc", DATA, 2, sid, sizeof(sid), err, sizeof(err)) != 0 &&
                                          strstr(err, "too short"));
    check("session", cdm_create_session(c, 0, "cenc", DATA, 8, sid, sizeof(sid), err, sizeof(err)) == 0 &&
                         !strcmp(sid, SID) && message == std::string((const char *) DATA, 8));
    check("no stored session", cdm_load_session(c, SID, err, sizeof(err)) != 0);
    check("licence", cdm_update_session(c, SID, DATA, 4, err, sizeof(err)) == 0 && keys_usable);
    for (int i = 0; i < 100 && !(timers && protections && challenges); i++) usleep(10000);
    check("timer, output protection and challenge come back", timers == 1 && protections == 1 && challenges == 1);

    uint8_t iv[16];
    memset(iv, 0xA5, sizeof(iv));
    cdm_sample s = {};
    s.scheme = 1;
    s.kid = (const uint8_t *) KEY;
    s.kid_len = 16;
    s.iv = iv;
    s.iv_len = 16;
    s.subs = SUBS;
    s.nsubs = 2;
    s.pts_us = 1234567890123;
    check("video", decrypt(c, 1, s) == 0 && last.is_video && last.data_size == sizeof(DATA) && last.iv_size == 16 &&
                       !memcmp(last_iv, iv, 16) && last.timestamp == s.pts_us);
    check("subsamples", last_subs.size() == 2 && last_subs[0].clear_bytes == 5 && last_subs[0].cipher_bytes == 16 &&
                            last_subs[1].clear_bytes == 0 && last_subs[1].cipher_bytes == 1);
    check("sound is no video for the library", decrypt(c, 0, s) == 0 && !last.is_video && last_subs.size() == 2);
    s.iv_len = 8;
    static const uint8_t half[16] = {0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5};
    check("vector of 8 bytes", decrypt(c, 1, s) == 0 && last.iv_size == 16 && !memcmp(last_iv, half, 16));
    s.iv = nullptr;
    s.iv_len = 0;
    static const uint8_t none[16] = {};
    check("no vector", decrypt(c, 1, s) == 0 && last.iv_size == 16 && !memcmp(last_iv, none, 16));
    s.scheme = 0;
    s.kid = nullptr;
    s.nsubs = 0;
    check("clear sample gets a usable key", decrypt(c, 1, s) == 0 && last.key_id_size == 16);
    s.scheme = 1;
    s.kid = (const uint8_t *) "another key ....";
    s.kid_len = 16;
    check("unknown key", decrypt(c, 1, s) == cdm::kNoKey);
    int before = decrypts;
    s.scheme = 2;
    check("cbcs is refused", decrypt(c, 1, s) == cdm::kDecryptError && decrypts == before);

    cdm_close(c);
    check("closed and destroyed once", closed == 1 && destroyed == 1);

    refuse = true;
    check("a later instance is refused", !cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err)));
    check("which says nothing about the library", cdm_supported("com.widevine.alpha") == 1);
}

static void unknown_table() {
    char err[200] = "";
    has_old = other_table = true;
    check("does not open", !cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err)) && err[0]);
    check("calls nothing", destroyed == 0 && !message.size());
    check("counts as missing from then on", cdm_supported("com.widevine.alpha") == 0);
}

static void both_libraries() {
    char err[200] = "";
    has_old = has_new = refuse = true;
    check("the newer one comes first", cdm_svp_version("com.widevine.alpha") == 40);
    check("it does not fit", !cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err)) &&
                                 refused == std::vector<int>({11, 10, 8}));
    refuse = false;
    check("the older one takes its place",
          cdm_supported("com.widevine.alpha") == 1 && cdm_svp_version("com.widevine.alpha") == 30);
    tvf_cdm *c = cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err));
    check("and opens", c != nullptr);
    if (c) cdm_close(c);
}

static void no_library() {
    char err[200] = "";
    check("Widevine is not there", cdm_supported("com.widevine.alpha") == 0);
    check("does not open", !cdm_open("com.widevine.alpha", &events, nullptr, err, sizeof(err)) && err[0]);
}

int main() {
    static const struct {
        const char *name;
        void (*run)();
    } tvs[] = {{"library of webOS 4", old_library},
               {"library with another table", unknown_table},
               {"both libraries", both_libraries},
               {"no library", no_library}};
    int bad = 0;
    for (const auto &tv : tvs) { /* a process each: cdm.cpp remembers whether a library fits */
        pid_t p = fork();
        if (!p) {
            tv.run();
            printf("%s: %d checks, %d failed\n", tv.name, checks, failed);
            exit(failed != 0);
        }
        int st = 0;
        waitpid(p, &st, 0);
        if (st) bad = 1, printf("%s: FAILED\n", tv.name);
    }
    return bad;
}
