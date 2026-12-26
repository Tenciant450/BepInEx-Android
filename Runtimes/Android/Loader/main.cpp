// BepInEx Android loader (arm64-v8a)
//
// Drop-in replacement for a Unity game's native launcher library (libmain.so).
// It hooks il2cpp_init with Dobby and, after IL2CPP has initialized, hosts
// libcoreclr.so directly (no UnityDoorstop required) and invokes
// BepInEx.Unity.IL2CPP's Doorstop.Entrypoint.Start managed method.
//
// BepInEx files are either placed by the app under BepInEx root or extracted
// from assets/bepinex.tar.gz on first launch.

#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <dlfcn.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <jni.h>
#include <android/log.h>
#include <signal.h>
#include <string>
#include <errno.h>
#include <ucontext.h>
#include <zlib.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>

#define LOGI(...) do { __android_log_print(ANDROID_LOG_INFO, "BepInExLoader", __VA_ARGS__); flog("I", __VA_ARGS__); } while(0)
#define LOGE(...) do { __android_log_print(ANDROID_LOG_ERROR, "BepInExLoader", __VA_ARGS__); flog("E", __VA_ARGS__); } while(0)

static char g_root[700] = {0};
static char g_logpath[800] = {0};
static char g_libdir[600] = {0};
static char g_filesdir[600] = {0};
static char g_clrdir[700] = {0};
static char g_apk[700] = {0};
static char g_pkg[256] = {0};
static char g_game_asm[1000] = {0};
static char g_dotnetdir[800] = {0};

static void apply_root(const char *libdir);
static void resolve_root(JNIEnv *env);

static void flog(const char *lvl, const char *fmt, ...) {
    if (!g_logpath[0]) return;
    FILE *f = fopen(g_logpath, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[%s] ", lvl);
    vfprintf(f, fmt, ap);
    fprintf(f, "\n");
    va_end(ap);
    fclose(f);
}

static int map_of(unsigned long a, char *out, size_t n) {
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) return 0;
    char ml[512];
    unsigned long lo, hi;
    int found = 0;
    while (fgets(ml, sizeof(ml), m)) {
        if (sscanf(ml, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) {
            snprintf(out, n, "%s", ml);
            found = 1;
            break;
        }
    }
    fclose(m);
    return found;
}

static void crash_probe(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = (ucontext_t *)uc;
    unsigned long pc = (unsigned long)u->uc_mcontext.pc;
    unsigned int *p = (unsigned int *)pc;
    char line[512];
    int n = snprintf(line, sizeof(line), "SIG %d addr=%p pc=%p", sig, si->si_addr, (void *)pc);
    for (int i = -6; i < 10; i++)
        n += snprintf(line + n, sizeof(line) - n, " %08x", p[i]);
    flog("E", "%s", line);
    for (int i = 0; i <= 30; i += 2)
        flog("E", "REG x%d=%016lx x%d=%016lx", i, (unsigned long)u->uc_mcontext.regs[i],
             i + 1, (unsigned long)u->uc_mcontext.regs[i + 1]);
    {
        char mm[512];
        if (map_of(pc, mm, sizeof(mm))) flog("E", "MAP %s", mm);
        unsigned long sp = (unsigned long)u->uc_mcontext.sp;
        unsigned long *stk = (unsigned long *)sp;
        int shown = 0;
        for (int i = 0; i < 1024 && shown < 24; i++) {
            unsigned long v = stk[i];
            if (v < 0x1000) continue;
            if (!map_of(v, mm, sizeof(mm))) continue;
            if (!strstr(mm, " xp ")) continue;
            flog("E", "STK +%04x %016lx %s", i * 8, v, strrchr(mm, '/') ? strrchr(mm, '/') : mm);
            shown++;
        }
    }
    _exit(9);
}

static void install_crash_probe() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_probe;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}

static bool mkdirs(const char *path) {
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { /* keep going */ }
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    struct stat st;
    return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool dir_writable(const char *path) {
    if (!mkdirs(path)) {
        LOGI("mkdirs failed: %s errno=%d (%s)", path, errno, strerror(errno));
        return false;
    }
    char probe[800];
    snprintf(probe, sizeof(probe), "%s/.wtest", path);
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        LOGI("write probe failed: %s errno=%d (%s)", probe, errno, strerror(errno));
        return false;
    }
    close(fd);
    unlink(probe);
    return true;
}

static void select_root(const char *path, const char *reason) {
    snprintf(g_root, sizeof(g_root), "%s", path);
    snprintf(g_logpath, sizeof(g_logpath), "%s/boot.log", g_root);
    if (!g_clrdir[0]) {
        const char *files = g_filesdir[0] ? g_filesdir : "/data/local/tmp";
        snprintf(g_clrdir, sizeof(g_clrdir), "%s/clr", files);
    }
    LOGI("root selected(%s): %s", reason, g_root);
}

static jobject current_application(JNIEnv *env) {
    if (!env) return nullptr;
    jclass at = env->FindClass("android/app/ActivityThread");
    if (!at) return nullptr;
    jmethodID m = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
    if (!m) return nullptr;
    return env->CallStaticObjectMethod(at, m);
}

static bool call_string_method(JNIEnv *env, jobject obj, const char *method, const char *sig, char *out, size_t n) {
    if (!env || !obj) return false;
    jclass cls = env->GetObjectClass(obj);
    if (!cls) return false;
    jmethodID mid = env->GetMethodID(cls, method, sig);
    if (!mid) return false;
    jstring value = (jstring)env->CallObjectMethod(obj, mid);
    if (!value) return false;
    const char *utf = env->GetStringUTFChars(value, nullptr);
    if (!utf) {
        env->DeleteLocalRef(value);
        return false;
    }
    snprintf(out, n, "%s", utf);
    env->ReleaseStringUTFChars(value, utf);
    env->DeleteLocalRef(value);
    return true;
}

static bool get_file_absolute_path(JNIEnv *env, jobject file, char *out, size_t n) {
    return call_string_method(env, file, "getAbsolutePath", "()Ljava/lang/String;", out, n);
}

static void resolve_root(JNIEnv *env) {
    g_root[0] = 0;
    g_filesdir[0] = 0;
    g_pkg[0] = 0;

    jobject app = current_application(env);
    jobject external_files = nullptr;

    if (env && app) {
        call_string_method(env, app, "getPackageName", "()Ljava/lang/String;", g_pkg, sizeof(g_pkg));
        jclass cls = env->GetObjectClass(app);
        jmethodID filesMid = cls ? env->GetMethodID(cls, "getFilesDir", "()Ljava/io/File;") : nullptr;
        jobject filesFile = filesMid ? env->CallObjectMethod(app, filesMid) : nullptr;
        if (filesFile && get_file_absolute_path(env, filesFile, g_filesdir, sizeof(g_filesdir))) {
            LOGI("filesDir=%s", g_filesdir);
        }
        if (!g_pkg[0] && g_filesdir[0]) {
            // /data/user/0/<pkg>/files -> extract package name
            const char *p = strstr(g_filesdir, "/data/");
            if (p) {
                const char *slash1 = strchr(p + 6, '/');
                if (slash1) {
                    const char *slash2 = strchr(slash1 + 1, '/');
                    if (slash2) {
                        size_t len = (size_t)(slash2 - (slash1 + 1));
                        if (len >= sizeof(g_pkg)) len = sizeof(g_pkg) - 1;
                        memcpy(g_pkg, slash1 + 1, len);
                        g_pkg[len] = 0;
                    }
                }
            }
        }

        jmethodID extMid = cls ? env->GetMethodID(cls, "getExternalFilesDir",
                                                  "(Ljava/lang/String;)Ljava/io/File;") : nullptr;
        external_files = extMid ? env->CallObjectMethod(app, extMid, (jstring)nullptr) : nullptr;
    }

    if (!g_filesdir[0] && g_pkg[0])
        snprintf(g_filesdir, sizeof(g_filesdir), "/data/data/%s/files", g_pkg);

    // 1) Public shared directory if the app has storage permission.
    const char *public_root = "/storage/emulated/0/.BepInEx";
    if (dir_writable(public_root)) {
        select_root(public_root, "public");
        if (app) env->DeleteLocalRef(app);
        return;
    }

    // 2) Android/data/<package>/files/.BepInEx (no storage permission needed).
    if (external_files) {
        char ext[600] = {0};
        if (get_file_absolute_path(env, external_files, ext, sizeof(ext))) {
            char candidate[700];
            snprintf(candidate, sizeof(candidate), "%s/.BepInEx", ext);
            LOGI("external candidate: %s", candidate);
            if (dir_writable(candidate)) {
                select_root(candidate, "external");
                if (app) env->DeleteLocalRef(app);
                return;
            }
        }
    }

    // 3) App-private files directory (always writable).
    if (g_filesdir[0]) {
        char candidate[700];
        snprintf(candidate, sizeof(candidate), "%s/BepInEx", g_filesdir);
        if (dir_writable(candidate)) {
            select_root(candidate, "internal");
            if (app) env->DeleteLocalRef(app);
            return;
        }
    }

    // 4) Last-resort defaults for unusual environments.
    if (g_pkg[0]) {
        char candidate[700];
        snprintf(candidate, sizeof(candidate), "/data/data/%s/files/BepInEx", g_pkg);
        if (dir_writable(candidate)) {
            select_root(candidate, "internal-fallback");
            if (app) env->DeleteLocalRef(app);
            return;
        }
    }
    LOGI("could not resolve writable BepInEx root");
    if (app) env->DeleteLocalRef(app);
}

// ---------------------------------------------------------------------------
// Optional payload extraction: assets/bepinex.tar.gz -> BepInEx root
// ---------------------------------------------------------------------------
struct TarCtx {
    char root[700];
    int fd = -1;
    long long dataLeft = 0;
    long long blockLeft = 0;
    int hdrFill = 0;
    unsigned char hdr[512];
    char pendingName[512] = {0};
    bool wantLongName = false;
    int files = 0;
    int dirs = 0;
};

static void tar_close_file(TarCtx *t) {
    if (t->fd >= 0) { close(t->fd); t->fd = -1; }
}

static void tar_begin_entry(TarCtx *t, const unsigned char *h) {
    char name[256];
    memset(name, 0, sizeof(name));
    memcpy(name, h, 100);
    if (t->pendingName[0]) {
        snprintf(name, sizeof(name), "%s", t->pendingName);
        t->pendingName[0] = 0;
    }
    char sizeBuf[16];
    memset(sizeBuf, 0, sizeof(sizeBuf));
    memcpy(sizeBuf, h + 124, 12);
    long long size = strtoll(sizeBuf, nullptr, 8);
    if (size < 0) size = 0;
    long long blocks = ((size + 511) / 512) * 512;
    char type = (char)h[156];
    int mode = (int)strtol((const char *)h + 100, nullptr, 8);
    if (mode <= 0) mode = 0644;

    const char *rel = name;
    if (strncmp(rel, "BepInEx/", 8) == 0) rel += 8;
    if (rel[0] == 0) { t->dataLeft = 0; t->blockLeft = 0; return; }

    if (type == 'L') {
        t->wantLongName = true;
        t->dataLeft = size;
        t->blockLeft = blocks;
        return;
    }
    if (type == 'x' || type == 'g' || type == 'K') {
        t->dataLeft = 0; t->blockLeft = blocks;
        return;
    }

    char full[1200];
    snprintf(full, sizeof(full), "%s/%s", t->root, rel);

    if (type == '5') {
        mkdirs(full);
        t->dirs++;
        t->dataLeft = 0;
        t->blockLeft = blocks;
        return;
    }
    if (type == '0' || type == 0 || type == '7') {
        char *slash = strrchr(full, '/');
        if (slash) { *slash = 0; mkdirs(full); *slash = '/'; }
        t->fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (t->fd >= 0) t->files++;
        t->dataLeft = size;
        t->blockLeft = blocks;
        return;
    }
    t->dataLeft = 0;
    t->blockLeft = blocks;
}

static void tar_feed(TarCtx *t, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        if (t->blockLeft > 0 || t->dataLeft > 0) {
            size_t n = (size_t)len - off;
            if (t->dataLeft > 0) {
                size_t w = (size_t)(t->dataLeft < (long long)n ? t->dataLeft : (long long)n);
                if (t->wantLongName) {
                    size_t cur = strlen(t->pendingName);
                    if (cur + w >= sizeof(t->pendingName)) w = sizeof(t->pendingName) - cur - 1;
                    memcpy(t->pendingName + cur, buf + off, w);
                    t->pendingName[cur + w] = 0;
                } else if (t->fd >= 0) {
                    size_t done = 0;
                    while (done < w) {
                        ssize_t r = write(t->fd, buf + off + done, w - done);
                        if (r <= 0) break;
                        done += (size_t)r;
                    }
                }
                t->dataLeft -= (long long)w;
                t->blockLeft -= (long long)w;
                off += w;
                if (t->dataLeft == 0 && !t->wantLongName) tar_close_file(t);
                if (t->dataLeft == 0) t->wantLongName = false;
                continue;
            }
            size_t w = (size_t)(t->blockLeft < (long long)n ? t->blockLeft : (long long)n);
            t->blockLeft -= (long long)w;
            off += w;
            continue;
        }
        size_t need = 512 - (size_t)t->hdrFill;
        size_t w = len - off < need ? len - off : need;
        memcpy(t->hdr + t->hdrFill, buf + off, w);
        t->hdrFill += (int)w;
        off += w;
        if (t->hdrFill == 512) {
            t->hdrFill = 0;
            bool zero = true;
            for (int i = 0; i < 512; i++) if (t->hdr[i]) { zero = false; break; }
            if (!zero) tar_begin_entry(t, t->hdr);
        }
    }
}

static uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool zip_locate(const char *apk, const char *want, uint32_t *method, uint64_t *compSize, uint64_t *dataOff) {
    FILE *f = fopen(apk, "rb");
    if (!f) { LOGE("open apk failed: %s", apk); return false; }
    if (fseeko(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long long fsz = (long long)ftello(f);
    if (fsz <= 22) { fclose(f); return false; }
    long long tailLen = fsz > 66000 ? 66000 : fsz;
    unsigned char *tail = (unsigned char *)malloc((size_t)tailLen);
    if (!tail) { fclose(f); return false; }
    fseeko(f, fsz - tailLen, SEEK_SET);
    size_t got = fread(tail, 1, (size_t)tailLen, f);
    long long eocd = -1;
    for (long long i = (long long)got - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) { eocd = i; break; }
    }
    if (eocd < 0) { free(tail); fclose(f); return false; }
    uint32_t cdCount = rd16(tail + eocd + 10);
    uint32_t cdSize = rd32(tail + eocd + 12);
    uint32_t cdOff = rd32(tail + eocd + 16);
    free(tail);
    if (!cdSize) { fclose(f); return false; }
    unsigned char *cd = (unsigned char *)malloc(cdSize);
    if (!cd) { fclose(f); return false; }
    fseeko(f, cdOff, SEEK_SET);
    if (fread(cd, 1, cdSize, f) != cdSize) { free(cd); fclose(f); return false; }

    bool found = false;
    size_t pos = 0;
    for (uint32_t i = 0; i < cdCount && pos + 46 < cdSize; i++) {
        if (rd32(cd + pos) != 0x02014b50) break;
        uint32_t nameLen = rd16(cd + pos + 28);
        uint32_t extraLen = rd16(cd + pos + 30);
        uint32_t cmtLen = rd16(cd + pos + 32);
        if (pos + 46 + nameLen > cdSize) break;
        if (nameLen == strlen(want) && memcmp(cd + pos + 46, want, nameLen) == 0) {
            *method = rd16(cd + pos + 10);
            *compSize = rd32(cd + pos + 20);
            uint32_t localOff = rd32(cd + pos + 42);
            unsigned char lh[30];
            fseeko(f, localOff, SEEK_SET);
            if (fread(lh, 1, 30, f) == 30 && rd32(lh) == 0x04034b50) {
                *dataOff = (uint64_t)localOff + 30 + rd16(lh + 26) + rd16(lh + 28);
                found = true;
            }
            break;
        }
        pos += 46 + nameLen + extraLen + cmtLen;
    }
    free(cd);
    fclose(f);
    return found;
}

static bool extract_payload_apk() {
    if (!g_apk[0]) return false;
    uint32_t method = 0;
    uint64_t compSize = 0, dataOff = 0;
    if (!zip_locate(g_apk, "assets/bepinex.tar.gz", &method, &compSize, &dataOff)) {
        LOGE("zip_locate failed in %s", g_apk);
        return false;
    }
    LOGI("apk payload: method=%u comp=%llu off=%llu", method, (unsigned long long)compSize, (unsigned long long)dataOff);

    unsigned char *inBuf = (unsigned char *)malloc(1 << 16);
    unsigned char *outBuf = (unsigned char *)malloc(1 << 16);
    if (!inBuf || !outBuf) { free(inBuf); free(outBuf); return false; }

    char tmpPath[800];
    snprintf(tmpPath, sizeof(tmpPath), "%s/.payload.tmp", g_root);
    mkdirs(g_root);
    bool firstOk = false;
    FILE *fin = fopen(g_apk, "rb");
    FILE *ftmp = fopen(tmpPath, "wb");
    if (fin && ftmp) {
        fseeko(fin, (off_t)dataOff, SEEK_SET);
        if (method == 0) {
            uint64_t remain = compSize;
            firstOk = true;
            while (remain) {
                size_t want = remain > (1 << 16) ? (1 << 16) : (size_t)remain;
                size_t n = fread(inBuf, 1, want, fin);
                if (!n) { firstOk = false; break; }
                if (fwrite(inBuf, 1, n, ftmp) != n) { firstOk = false; break; }
                remain -= n;
            }
        } else {
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -15) == Z_OK) {
                uint64_t remain = compSize;
                firstOk = true;
                bool fin2 = false;
                while (!fin2) {
                    size_t want = remain > (1 << 16) ? (1 << 16) : (size_t)remain;
                    size_t n = want ? fread(inBuf, 1, want, fin) : 0;
                    remain -= n;
                    zs.next_in = inBuf;
                    zs.avail_in = (uInt)n;
                    int flush = (n == 0 || remain == 0) ? Z_FINISH : Z_NO_FLUSH;
                    do {
                        zs.next_out = outBuf;
                        zs.avail_out = (1 << 16);
                        int rc = inflate(&zs, flush);
                        size_t produced = (1 << 16) - zs.avail_out;
                        if (produced && fwrite(outBuf, 1, produced, ftmp) != produced) { firstOk = false; fin2 = true; break; }
                        if (rc == Z_STREAM_END) { fin2 = true; break; }
                        if (rc != Z_OK && rc != Z_BUF_ERROR) { firstOk = false; fin2 = true; break; }
                    } while (zs.avail_out == 0);
                }
                inflateEnd(&zs);
            }
        }
    }
    if (fin) fclose(fin);
    if (ftmp) fclose(ftmp);
    if (!firstOk) { LOGE("stage1 (zip->tar.gz) failed"); remove(tmpPath); free(inBuf); free(outBuf); return false; }

    static TarCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.root, sizeof(ctx.root), "%s", g_root);
    int total = 0;
    FILE *fg = fopen(tmpPath, "rb");
    if (fg) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, 15 + 16) == Z_OK) {
            bool fin3 = false;
            while (!fin3) {
                size_t n = fread(inBuf, 1, (1 << 16), fg);
                zs.next_in = inBuf;
                zs.avail_in = (uInt)n;
                int flush = (n == 0) ? Z_FINISH : Z_NO_FLUSH;
                do {
                    zs.next_out = outBuf;
                    zs.avail_out = (1 << 16);
                    int rc = inflate(&zs, flush);
                    size_t produced = (1 << 16) - zs.avail_out;
                    if (produced) { tar_feed(&ctx, outBuf, produced); total += (int)produced; }
                    if (rc == Z_STREAM_END) { fin3 = true; break; }
                    if (rc != Z_OK && rc != Z_BUF_ERROR) { LOGE("inflate(gz) rc=%d", rc); fin3 = true; break; }
                } while (zs.avail_out == 0);
            }
            inflateEnd(&zs);
        }
        fclose(fg);
    }
    remove(tmpPath);
    free(inBuf);
    free(outBuf);
    tar_close_file(&ctx);
    LOGI("payload extracted(apk): %d files, %d dirs, %d bytes", ctx.files, ctx.dirs, total);
    return total > 0;
}

static bool extract_payload(JNIEnv *env, jobject app) {
    if (!env || !app) return false;
    jclass appCls = env->GetObjectClass(app);
    jmethodID getAssets = env->GetMethodID(appCls, "getAssets", "()Landroid/content/res/AssetManager;");
    if (!getAssets) return false;
    jobject am = env->CallObjectMethod(app, getAssets);
    if (!am) return false;
    AAssetManager *mgr = AAssetManager_fromJava(env, am);
    if (!mgr) return false;
    AAsset *a = AAssetManager_open(mgr, "bepinex.tar.gz", AASSET_MODE_STREAMING);
    if (!a) { LOGE("asset bepinex.tar.gz not found"); return false; }

    static TarCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.root, sizeof(ctx.root), "%s", g_root);
    mkdirs(g_root);

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 15 + 16) != Z_OK) { AAsset_close(a); return false; }

    unsigned char inBuf[65536];
    unsigned char outBuf[65536];
    int total = 0;
    for (;;) {
        int n = AAsset_read(a, inBuf, sizeof(inBuf));
        if (n < 0) break;
        zs.next_in = inBuf;
        zs.avail_in = (uInt)n;
        int flush = (n == 0) ? Z_FINISH : Z_NO_FLUSH;
        do {
            zs.next_out = outBuf;
            zs.avail_out = sizeof(outBuf);
            int rc = inflate(&zs, flush);
            size_t produced = sizeof(outBuf) - zs.avail_out;
            if (produced) { tar_feed(&ctx, outBuf, produced); total += (int)produced; }
            if (rc == Z_STREAM_END) goto done;
            if (rc != Z_OK && rc != Z_BUF_ERROR) { LOGE("inflate rc=%d", rc); goto done; }
        } while (zs.avail_out == 0);
        if (n == 0) break;
    }
done:
    inflateEnd(&zs);
    AAsset_close(a);
    tar_close_file(&ctx);
    LOGI("payload extracted(asset): %d files, %d dirs, %d bytes", ctx.files, ctx.dirs, total);
    return total > 0;
}

static const char *kPayloadVersion = "bepinex-android-fork-1";

static void ensure_payload(JNIEnv *env) {
    char marker[800];
    snprintf(marker, sizeof(marker), "%s/.bepx_version", g_root);
    char cur[128] = {0};
    FILE *f = fopen(marker, "r");
    if (f) { if (fgets(cur, sizeof(cur), f)) { char *nl = strchr(cur, '\n'); if (nl) *nl = 0; } fclose(f); }
    if (strcmp(cur, kPayloadVersion) == 0) { LOGI("payload up to date"); return; }

    // Payload is bundled with the APK and must be refreshed after app updates.
    // A manual install can opt out by creating <root>/.no_payload_extract.
    char noExtract[800];
    snprintf(noExtract, sizeof(noExtract), "%s/.no_payload_extract", g_root);
    if (access(noExtract, F_OK) == 0) {
        LOGI("manual payload flag found, skipping payload extraction");
        return;
    }

    LOGI("extracting payload to %s ...", g_root);
    mkdirs(g_root);
    bool ok = extract_payload_apk();
    if (!ok && env) {
        LOGE("apk extraction failed, falling back to assets");
        jobject app = current_application(env);
        if (app) { ok = extract_payload(env, app); env->DeleteLocalRef(app); }
    }
    if (!ok) { LOGE("extraction failed"); return; }
    f = fopen(marker, "w");
    if (f) { fprintf(f, "%s\n", kPayloadVersion); fclose(f); }
    char plugins[800];
    snprintf(plugins, sizeof(plugins), "%s/plugins", g_root);
    mkdirs(plugins);
    LOGI("payload ready at %s", g_root);
}

static void set_env(const char *k, const char *v) {
    setenv(k, v, 1);
    LOGI("env %s=%s", k, v);
}

static void read_env_file(const char *path) {
    FILE *ef = fopen(path, "r");
    if (!ef) return;
    LOGI("reading env overrides from %s", path);
    char line[1024];
    while (fgets(line, sizeof(line), ef)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        LOGI("env(override) %s=%s", line, eq + 1);
    }
    fclose(ef);
}

static void copy_if_changed(const char *src, const char *dst) {
    struct stat ss, ds;
    if (stat(src, &ss) != 0) return;
    if (stat(dst, &ds) == 0 && ds.st_size == ss.st_size) return;
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    int in = open(src, O_RDONLY);
    if (in < 0) { LOGE("copy: open %s failed", src); return; }
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { LOGE("copy: create %s failed", tmp); close(in); return; }
    char buf[65536];
    ssize_t n;
    bool ok = true;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = false;
    close(in);
    close(out);
    if (!ok) { unlink(tmp); LOGE("copy: write failed %s", tmp); return; }
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        LOGE("copy: rename %s -> %s failed: %s", tmp, dst, strerror(errno));
        return;
    }
    LOGI("copied %s -> %s (%lld bytes)", src, dst, (long long)ss.st_size);
}

static void find_dotnet_dir() {
    char candidate[900];
    snprintf(candidate, sizeof(candidate), "%s/dotnet", g_root);
    char corelib[1000];
    snprintf(corelib, sizeof(corelib), "%s/System.Private.CoreLib.dll", candidate);
    if (access(corelib, R_OK) == 0) {
        snprintf(g_dotnetdir, sizeof(g_dotnetdir), "%s", candidate);
        return;
    }
    snprintf(candidate, sizeof(candidate), "%s/dotnet11", g_root);
    snprintf(corelib, sizeof(corelib), "%s/System.Private.CoreLib.dll", candidate);
    if (access(corelib, R_OK) == 0) {
        snprintf(g_dotnetdir, sizeof(g_dotnetdir), "%s", candidate);
        return;
    }
    snprintf(g_dotnetdir, sizeof(g_dotnetdir), "%s/dotnet", g_root);
}

static void apply_root(const char *libdir) {
    char buf[1200];

    if (!g_clrdir[0]) {
        const char *files = g_filesdir[0] ? g_filesdir : "/data/local/tmp";
        snprintf(g_clrdir, sizeof(g_clrdir), "%s/clr", files);
    }
    mkdirs(g_clrdir);

    // Turn the game assembly path into something readable for BepInEx/UnityInfo.
    if (!g_game_asm[0]) {
        if (libdir[0])
            snprintf(g_game_asm, sizeof(g_game_asm), "%s/libil2cpp.so", libdir);
        else
            snprintf(g_game_asm, sizeof(g_game_asm), "%s/libil2cpp.so", g_root);
    }

    set_env("DOORSTOP_ENABLED", "1");
    snprintf(buf, sizeof(buf), "%s/core/BepInEx.Unity.IL2CPP.dll", g_root);
    set_env("DOORSTOP_TARGET_ASSEMBLY", buf);
    set_env("DOORSTOP_INVOKE_DLL_PATH", buf);
    snprintf(buf, sizeof(buf), "%s/core", g_root);
    set_env("DOORSTOP_MANAGED_FOLDER_DIR", buf);
    set_env("DOORSTOP_PROCESS_PATH", g_game_asm);
    snprintf(buf, sizeof(buf), "%s/core:%s/dotnet:%s/interop", g_root, g_root, g_root);
    set_env("DOORSTOP_DLL_SEARCH_DIRS", buf);

    set_env("BEPINEX_ROOT", g_root);
    set_env("BEPINEX_ANDROID", "1");
    snprintf(buf, sizeof(buf), "%s/core", g_root);
    set_env("BEPINEX_CORE_DIR", buf);
    snprintf(buf, sizeof(buf), "%s/dotnet", g_root);
    set_env("BEPINEX_MONO_BCL", buf);
    set_env("BEPINEX_GAME_ASSEMBLY_PATH", g_game_asm);

    // Defaults for Unity IL2CPP on Android. Can be overridden in bepinex_env.
    set_env("BEPINEX_UNITY_VERSION", "2022.3.62f3");
    // CoreCLR's W^X double mapping on Android may produce non-executable JIT pages.
    set_env("DOTNET_EnableWriteXorExecute", "0");
    // MonoMod's default DynamicMethod backend relies on Mono internals; use Cecil under CoreCLR.
    set_env("MONOMOD_DMD_TYPE", "cecil");

    // Per-app overrides, e.g. BEPINEX_UNITY_VERSION=2022.3.62f3
    snprintf(buf, sizeof(buf), "%s/bepinex_env", g_root);
    read_env_file(buf);
    if (g_filesdir[0]) {
        snprintf(buf, sizeof(buf), "%s/bepinex_env", g_filesdir);
        read_env_file(buf);
    }

    // Copy CoreCLR native libs and System.Private.CoreLib.dll to the writable clr dir.
    // Prefer the APK native library dir, but also accept the generic layout
    // <BepInEx root>/clr/<lib>.so so a payload-only zip works without repacking lib/.
    {
        static const char *kLibs[] = {
            "libcoreclr.so", "libclrjit.so", "libmscordaccore.so",
            "libSystem.Native.so", "libSystem.Globalization.Native.so",
            "libSystem.IO.Compression.Native.so", "libSystem.Net.Security.Native.so",
            "libSystem.Security.Cryptography.Native.OpenSsl.so",
            "libSystem.Security.Cryptography.Native.Android.so",
        };
        for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); i++) {
            char src[1000], fallback[1000], dst[1000];
            snprintf(src, sizeof(src), "%s/%s", libdir, kLibs[i]);
            snprintf(fallback, sizeof(fallback), "%s/clr/%s", g_root, kLibs[i]);
            if (access(src, R_OK) != 0) snprintf(src, sizeof(src), "%s", fallback);
            if (access(src, R_OK) != 0) continue;
            snprintf(dst, sizeof(dst), "%s/%s", g_clrdir, kLibs[i]);
            copy_if_changed(src, dst);
        }
    }
    find_dotnet_dir();
    {
        char src[1100], dst[1100];
        snprintf(src, sizeof(src), "%s/System.Private.CoreLib.dll", g_dotnetdir);
        snprintf(dst, sizeof(dst), "%s/System.Private.CoreLib.dll", g_clrdir);
        if (access(src, R_OK) == 0) copy_if_changed(src, dst);
        else { snprintf(src, sizeof(src), "%s/clr/System.Private.CoreLib.dll", g_root); copy_if_changed(src, dst); }
    }
}

static char *build_tpa() {
    const char *dirs[2] = { g_dotnetdir, nullptr };
    char coreDir[900];
    snprintf(coreDir, sizeof(coreDir), "%s/core", g_root);
    dirs[1] = coreDir;

    size_t cap = 1 << 20;
    char *tpa = (char *)calloc(cap, 1);
    if (!tpa) return nullptr;
    int count = 0;
    for (int di = 0; di < 2; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) { LOGE("opendir %s failed", dirs[di]); continue; }
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            size_t len = strlen(ent->d_name);
            if (len < 5 || strcmp(ent->d_name + len - 4, ".dll") != 0) continue;
            size_t used = strlen(tpa);
            if (used + len + strlen(dirs[di]) + 4 >= cap) break;
            snprintf(tpa + used, cap - used, "%s%s/%s", used ? ":" : "", dirs[di], ent->d_name);
            count++;
        }
        closedir(d);
    }
    LOGI("TPA built: %d assemblies, %zu bytes", count, strlen(tpa));
    return tpa;
}

typedef int (*coreclr_initialize_fn)(const char *exePath,
                                     const char *appDomainFriendlyName,
                                     int propertyCount,
                                     const char **propertyKeys,
                                     const char **propertyValues,
                                     void **hostHandle,
                                     unsigned int *domainId);
typedef int (*coreclr_create_delegate_fn)(void *hostHandle,
                                          unsigned int domainId,
                                          const char *entryPointAssemblyName,
                                          const char *entryPointTypeName,
                                          const char *entryPointMethodName,
                                          void **delegateOut);

static bool boot_coreclr() {
    char coreclrPath[1000];
    snprintf(coreclrPath, sizeof(coreclrPath), "%s/libcoreclr.so", g_clrdir);
    void *coreclr = dlopen(coreclrPath, RTLD_NOW | RTLD_LOCAL);
    if (!coreclr) {
        LOGE("dlopen %s failed: %s", coreclrPath, dlerror());
        return false;
    }

    auto initialize = (coreclr_initialize_fn)dlsym(coreclr, "coreclr_initialize");
    auto createDelegate = (coreclr_create_delegate_fn)dlsym(coreclr, "coreclr_create_delegate");
    if (!initialize || !createDelegate) {
        LOGE("coreclr hosting exports missing: init=%p create=%p", (void *)initialize, (void *)createDelegate);
        return false;
    }

    char *tpa = build_tpa();
    if (!tpa) return false;

    char appPaths[1200];
    snprintf(appPaths, sizeof(appPaths), "%s:%s/core", g_dotnetdir, g_root);
    char nativeDirs[1600];
    snprintf(nativeDirs, sizeof(nativeDirs), "%s:%s:%s/core", g_libdir, g_clrdir, g_root);

    const char *keys[] = {
        "TRUSTED_PLATFORM_ASSEMBLIES",
        "APP_PATHS",
        "APP_NI_PATHS",
        "NATIVE_DLL_SEARCH_DIRECTORIES",
        "System.GC.Server",
    };
    const char *values[] = {
        tpa,
        appPaths,
        appPaths,
        nativeDirs,
        "false",
    };

    void *host = nullptr;
    unsigned int domain = 0;
    LOGI("coreclr_initialize begin");
    int rc = initialize(g_game_asm, "BepInEx", 5, keys, values, &host, &domain);
    free(tpa);
    LOGI("coreclr_initialize rc=0x%x host=%p domain=%u", rc, host, domain);
    if (rc != 0) return false;

    void *entry = nullptr;
    rc = createDelegate(host, domain, "BepInEx.Unity.IL2CPP", "Doorstop.Entrypoint", "Start", &entry);
    LOGI("coreclr_create_delegate rc=0x%x entry=%p", rc, entry);
    if (rc != 0 || !entry) return false;

    ((void (*)(void))entry)();
    LOGI("BepInEx entrypoint returned");
    return true;
}

typedef int (*il2cpp_init_t)(const char *);
static il2cpp_init_t g_orig_init = nullptr;
static JavaVM *g_vm = nullptr;
static bool g_booted = false;
static bool g_hooked = false;

static int my_il2cpp_init(const char *domain) {
    int r = g_orig_init ? g_orig_init(domain) : -1;
    LOGI("il2cpp_init -> %d", r);
    if (!g_booted) {
        g_booted = true;
        JNIEnv *env = nullptr;
        bool attached = false;
        if (g_vm) {
            if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
                if (g_vm->AttachCurrentThread(&env, nullptr) == JNI_OK) attached = true;
            }
        }
        resolve_root(env);
        apply_root(g_libdir);
        ensure_payload(env);
        find_dotnet_dir();
        {
            char src[1100], dst[1100];
            snprintf(src, sizeof(src), "%s/System.Private.CoreLib.dll", g_dotnetdir);
            snprintf(dst, sizeof(dst), "%s/System.Private.CoreLib.dll", g_clrdir);
            if (access(src, R_OK) == 0) copy_if_changed(src, dst);
        }
        if (attached) g_vm->DetachCurrentThread();
        LOGI("boot_coreclr begin");
        boot_coreclr();
    }
    return r;
}

static void install_hook() {
    if (g_hooked) return;

    void *orig = dlopen("libmain_orig.so", RTLD_NOW | RTLD_GLOBAL);
    LOGI("libmain_orig=%p %s", orig, orig ? "ok" : dlerror());

    void *dobby = dlopen("libdobby.so", RTLD_NOW);
    if (!dobby) { LOGE("dobby dlopen failed: %s", dlerror()); return; }
    typedef int (*dobby_hook_t)(void *, void *, void **);
    dobby_hook_t hook = (dobby_hook_t)dlsym(dobby, "DobbyHook");
    if (!hook) { LOGE("no DobbyHook: %s", dlerror()); return; }

    void *il2cpp = dlopen("libil2cpp.so", RTLD_NOW);
    if (!il2cpp) { LOGE("il2cpp dlopen failed: %s", dlerror()); return; }
    void *init = dlsym(il2cpp, "il2cpp_init");
    if (!init) { LOGE("no il2cpp_init: %s", dlerror()); return; }

    Dl_info info;
    if (dladdr(init, &info) && info.dli_fname)
        snprintf(g_game_asm, sizeof(g_game_asm), "%s", info.dli_fname);
    else if (g_libdir[0])
        snprintf(g_game_asm, sizeof(g_game_asm), "%s/libil2cpp.so", g_libdir);

    int hr = hook(init, (void *)my_il2cpp_init, (void **)&g_orig_init);
    if (hr == 0) g_hooked = true;
    LOGI("DobbyHook(il2cpp_init) -> %d orig=%p game_asm=%s", hr, (void *)g_orig_init, g_game_asm);
}

__attribute__((constructor))
static void loader_init() {
    __android_log_print(ANDROID_LOG_INFO, "BepInExLoader", "loader_init enter");
    install_crash_probe();

    if (access("/data/data/com.innersloth.spacemafia/files/pause", F_OK) == 0) {
        __android_log_print(ANDROID_LOG_INFO, "BepInExLoader", "pause file found, sleeping 40s");
        sleep(40);
    }

    char libdir[600] = {0};
    Dl_info info;
    if (dladdr((void *)&loader_init, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        if (slash) {
            size_t n = (size_t)(slash - info.dli_fname);
            if (n >= sizeof(libdir)) n = sizeof(libdir) - 1;
            memcpy(libdir, info.dli_fname, n);
        }
    }
    snprintf(g_libdir, sizeof(g_libdir), "%s", libdir);
    {
        const char *mark = strstr(libdir, "/lib/");
        if (mark) snprintf(g_apk, sizeof(g_apk), "%.*s/base.apk", (int)(mark - libdir), libdir);
    }
    __android_log_print(ANDROID_LOG_INFO, "BepInExLoader", "libdir=%s apk=%s", g_libdir, g_apk);
    install_hook();
}

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    g_vm = vm;
    if (!g_hooked) install_hook();

    void *orig = dlopen("libmain_orig.so", RTLD_NOW | RTLD_GLOBAL);
    if (!orig) {
        LOGI("JNI_OnLoad: libmain_orig.so not present, loader remains standalone");
        return JNI_VERSION_1_6;
    }
    typedef jint (*onload_t)(JavaVM *, void *);
    onload_t f = (onload_t)dlsym(orig, "JNI_OnLoad");
    if (!f) { LOGE("JNI_OnLoad: symbol missing"); return JNI_VERSION_1_6; }
    jint v = f(vm, reserved);
    LOGI("JNI_OnLoad forwarded -> 0x%x", v);
    return v;
}