/*
 * mz_platform.c - see mz_platform.h.
 *
 * Mobile builds ship NO game data.  The user imports it once:
 *
 *   Android: on first launch the app asks for the folder that contains
 *            TheTreasuresofMontezuma.exe with the system document tree picker
 *            (GameImporter.java) and copies it to
 *            <external files dir>/game/ (= Android/data/<pkg>/files/game).
 *            That directory is writable and can also be filled by hand with
 *            adb push / a file manager, which is checked before prompting.
 *   iOS:     the app's Documents folder is visible in the Files app
 *            (UIFileSharingEnabled + LSSupportsOpeningDocumentsInPlace).  The
 *            user copies the game there (Documents/ or Documents/game/ or
 *            Documents/<folder>/) and the launcher boots it in place.
 *
 * Both also accept data bundled inside the APK / app bundle (assets/game,
 * <bundle>/game) for developer builds; the CI / release builds do not bundle
 * anything.  A one-level subdirectory is searched too, because users often
 * pick/copy the parent folder instead of the folder holding the EXE.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>

#include "mz_platform.h"

#if !defined(__ANDROID__) && !defined(MZ_IOS)

const char *mz_platform_game_exe(const char *arg) {
    return arg;
}

void mz_platform_log_init(void) {}

#else

static int mkdir_p(const char *path) {
    char tmp[1024];
    size_t n = strlen(path);
    size_t i;
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (i = 1; i < n; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* Look for the EXE in `dir` and, failing that, in an immediate subdirectory
 * (the user picked/copied the parent folder).  On success copies the full
 * path of the EXE into `out` and returns 1. */
static int find_exe_in(const char *dir, char *out, size_t outsz) {
    char p[1400];
    DIR *d;
    struct dirent *de;
    if (!dir || !*dir) return 0;
    if (snprintf(p, sizeof p, "%s/TheTreasuresofMontezuma.exe", dir) >= (int)sizeof p)
        return 0;
    if (access(p, R_OK) == 0) {
        if (out) snprintf(out, outsz, "%s", p);
        return 1;
    }
    d = opendir(dir);
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (snprintf(p, sizeof p, "%s/%s/TheTreasuresofMontezuma.exe",
                     dir, de->d_name) >= (int)sizeof p)
            continue;
        if (access(p, R_OK) == 0) {
            closedir(d);
            if (out) snprintf(out, outsz, "%s", p);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

#endif /* mobile */

/* ======================================================================== */
/* Android: user import -> <external files>/game (or <internal>/game)       */
/* ======================================================================== */
#if defined(__ANDROID__)

#include <jni.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_system.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <pthread.h>

/* --- logcat bridge: native diagnostics are fprintf(stderr, ...) --------- */
static int g_log_pipe[2] = { -1, -1 };

static void *log_reader(void *arg) {
    char buf[1024];
    ssize_t n;
    (void)arg;
    while ((n = read(g_log_pipe[0], buf, sizeof buf - 1)) > 0) {
        char *p, *nl;
        buf[n] = 0;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        p = buf;
        while ((nl = strchr(p, '\n')) != NULL) {
            *nl = 0;
            __android_log_print(ANDROID_LOG_INFO, "montezuma", "%s", p);
            p = nl + 1;
        }
        if (*p) __android_log_print(ANDROID_LOG_INFO, "montezuma", "%s", p);
    }
    return NULL;
}

void mz_platform_log_init(void) {
    pthread_t th;
    if (g_log_pipe[0] >= 0) return;
    if (pipe(g_log_pipe) != 0) return;
    dup2(g_log_pipe[1], 1);
    dup2(g_log_pipe[1], 2);
    close(g_log_pipe[1]);
    g_log_pipe[1] = -1;
    if (pthread_create(&th, NULL, log_reader, NULL) == 0)
        pthread_detach(th);
}

/* GameImporter states, see platform/android/.../GameImporter.java */
enum {
    GI_IDLE = 0,
    GI_RUNNING = 1,
    GI_DONE = 2,
    GI_FAILED = 3,
    GI_CANCELLED = 4
};

/* --- developer fallback: unpack assets/game embedded in the APK ---------- */
static int asset_copy_file(AAssetManager *mgr, const char *asset_path,
                           const char *dst_path) {
    AAsset *a = AAssetManager_open(mgr, asset_path, AASSET_MODE_STREAMING);
    char buf[65536];
    int fd, n, rc = 0;
    if (!a) return -1;                       /* directory, or missing */
    fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { AAsset_close(a); return -1; }
    while ((n = AAsset_read(a, buf, sizeof buf)) > 0) {
        int off = 0;
        while (off < n) {
            ssize_t w = write(fd, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += (int)w;
        }
        if (rc) break;
    }
    if (n < 0) rc = -1;
    close(fd);
    AAsset_close(a);
    if (rc != 0) unlink(dst_path);
    return rc;
}

static int asset_copy_dir(AAssetManager *mgr, const char *asset_dir,
                          const char *dst_dir) {
    AAssetDir *d = AAssetManager_openDir(mgr, asset_dir);
    const char *name;
    char apath[1024], dpath[1024];
    if (!d) return -1;
    if (mkdir_p(dst_dir) != 0) { AAssetDir_close(d); return -1; }
    while ((name = AAssetDir_getNextFileName(d)) != NULL) {
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (snprintf(apath, sizeof apath, "%s/%s", asset_dir, name) >= (int)sizeof apath ||
            snprintf(dpath, sizeof dpath, "%s/%s", dst_dir, name) >= (int)sizeof dpath)
            continue;
        if (asset_copy_file(mgr, apath, dpath) == 0) continue;
        /* not a file: a directory (possibly empty) */
        asset_copy_dir(mgr, apath, dpath);
    }
    AAssetDir_close(d);
    return 0;
}

static int asset_has_game(AAssetManager *mgr) {
    AAssetDir *d = AAssetManager_openDir(mgr, "game");
    const char *name;
    int has = 0;
    if (!d) return 0;
    while ((name = AAssetDir_getNextFileName(d)) != NULL) {
        if (strcmp(name, ".") && strcmp(name, "..")) { has = 1; break; }
    }
    AAssetDir_close(d);
    return has;
}

/* --- Java bridge (SDLActivity.requestGameImport / gameImportState) -------- */

/* AAssetManager_fromJava() wants an android.content.res.AssetManager, NOT the
 * Activity.  Passing the Activity makes CheckJNI (on by default for a
 * debuggable build) abort the whole process before the import dialog can
 * appear -- exactly the "opens and immediately quits" symptom.  Resolve the
 * AssetManager through Context.getAssets() instead, and never leave a pending
 * JNI exception behind for the following calls. */
static AAssetManager *asset_manager_for(JNIEnv *env, jobject activity) {
    jclass cls;
    jmethodID mid;
    jobject am;
    AAssetManager *mgr;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    cls = (*env)->GetObjectClass(env, activity);
    if (!cls) return NULL;
    mid = (*env)->GetMethodID(env, cls, "getAssets",
                              "()Landroid/content/res/AssetManager;");
    (*env)->DeleteLocalRef(env, cls);
    if (!mid) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return NULL;
    }
    am = (*env)->CallObjectMethod(env, activity, mid);   /* Context.getAssets */
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return NULL;
    }
    if (!am) return NULL;
    mgr = AAssetManager_fromJava(env, am);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        mgr = NULL;
    }
    (*env)->DeleteLocalRef(env, am);
    return mgr;
}

static int gi_request(JNIEnv *env, jobject activity) {
    jclass cls;
    jmethodID mid;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    cls = (*env)->GetObjectClass(env, activity);
    if (!cls) return -1;
    mid = (*env)->GetStaticMethodID(env, cls, "requestGameImport", "()V");
    if (!mid) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
        return -1;
    }
    (*env)->CallStaticVoidMethod(env, cls, mid);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
        return -1;
    }
    (*env)->DeleteLocalRef(env, cls);
    return 0;
}

/* Block the SDL thread (not the UI thread) until the import finishes, fails,
 * is cancelled, or the timeout (ms) expires.  Returns the final state. */
static int gi_wait(JNIEnv *env, jobject activity, int timeout_ms) {
    jclass cls;
    jmethodID mid;
    int waited = 0, st = GI_IDLE;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    cls = (*env)->GetObjectClass(env, activity);
    if (!cls) return GI_FAILED;
    mid = (*env)->GetStaticMethodID(env, cls, "gameImportState", "()I");
    if (!mid) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
        return GI_FAILED;
    }
    while (waited < timeout_ms) {
        st = (int)(*env)->CallStaticIntMethod(env, cls, mid);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            st = GI_FAILED;
            break;
        }
        if (st == GI_DONE || st == GI_FAILED || st == GI_CANCELLED) break;
        usleep(100000);
        waited += 100;
    }
    (*env)->DeleteLocalRef(env, cls);
    return st;
}

static int find_game(const char *store, char *out, size_t outsz) {
    char dir[1200];
    if (!store || !*store) return 0;
    if (snprintf(dir, sizeof dir, "%s/game", store) >= (int)sizeof dir) return 0;
    return find_exe_in(dir, out, outsz);
}

const char *mz_platform_game_exe(const char *arg) {
    static char exe[1400];
    const char *ext, *intl;
    JNIEnv *env;
    jobject activity;
    AAssetManager *mgr;
    (void)arg;                               /* Android has no usable argv path */
    ext = SDL_AndroidGetExternalStoragePath();
    intl = SDL_AndroidGetInternalStoragePath();

    /* 1. already imported (or pushed by hand) into the app's own dirs */
    if (find_game(ext, exe, sizeof exe) || find_game(intl, exe, sizeof exe))
        return exe;

    env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    activity = (jobject)SDL_AndroidGetActivity();
    if (!env || !activity) {
        fprintf(stderr, "[platform] no JNI env / activity\n");
        return NULL;
    }
    mgr = asset_manager_for(env, activity);

    /* 2. developer fallback: assets/game embedded in the APK (never in a
     *    release build; handy when testing without the picker). */
    if (mgr && asset_has_game(mgr)) {
        char dir[1200];
        if (intl && snprintf(dir, sizeof dir, "%s/game", intl) < (int)sizeof dir) {
            __android_log_print(ANDROID_LOG_INFO, "montezuma",
                                "unpacking assets/game to %s", dir);
            asset_copy_dir(mgr, "game", dir);
            if (find_game(intl, exe, sizeof exe)) return exe;
        }
    }

    /* 3. first run: ask the user to pick the game folder; GameImporter copies
     *    it to <external files>/game/ and reports progress through getState(). */
    __android_log_print(ANDROID_LOG_INFO, "montezuma",
                        "no game data yet, requesting import (ext=%s)",
                        ext ? ext : "(null)");
    if (gi_request(env, activity) != 0) {
        fprintf(stderr, "[platform] cannot start the import dialog\n");
        return NULL;
    }
    {
        int st = gi_wait(env, activity, 30 * 60 * 1000);
        if (st == GI_DONE) {
            if (find_game(ext, exe, sizeof exe) || find_game(intl, exe, sizeof exe)) {
                __android_log_print(ANDROID_LOG_INFO, "montezuma",
                                    "game data ready: %s", exe);
                return exe;
            }
            fprintf(stderr, "[platform] import finished but the EXE is missing\n");
            return NULL;
        }
        if (st == GI_CANCELLED)
            __android_log_print(ANDROID_LOG_INFO, "montezuma", "import cancelled");
        else if (st == GI_FAILED)
            __android_log_print(ANDROID_LOG_ERROR, "montezuma", "import failed");
        else
            __android_log_print(ANDROID_LOG_ERROR, "montezuma", "import timed out");
        return NULL;
    }
}

#endif /* __ANDROID__ */

/* ======================================================================== */
/* iOS: user import -> <Documents> (Files app) ; bundle/game fallback       */
/* ======================================================================== */
#if defined(MZ_IOS)

#include <SDL2/SDL_filesystem.h>
#include <SDL2/SDL_messagebox.h>

/* platform/ios/mz_ios_ui.m (Objective-C, compiled into the app bundle). */
void mz_ios_log_init(void);
int mz_ios_show_import_guide(const char *documents_path, const char *reason);

/* An EXE on its own is not a usable import: the lifted game immediately opens
 * Data/... and Music/..., and a missing tree used to crash before the user
 * could see any diagnostic. Return a short reason for the import screen. */
static const char *incomplete_game_data(const char *exe) {
    char dir[1200], p[1300];
    char *slash;
    size_t n;
    if (!exe || !*exe) return "no executable";
    n = strlen(exe);
    if (n >= sizeof dir) return "path too long";
    memcpy(dir, exe, n + 1);
    slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    else strcpy(dir, ".");
    if (snprintf(p, sizeof p, "%s/Data", dir) < (int)sizeof p && access(p, F_OK) != 0)
        return "Data/ folder is missing";
    if (snprintf(p, sizeof p, "%s/Music", dir) < (int)sizeof p && access(p, F_OK) != 0)
        return "Music/ folder is missing";
    return NULL;
}

void mz_platform_log_init(void) {
    mz_ios_log_init();
}

static int copy_tree(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d;
        struct dirent *de;
        if (mkdir_p(dst) != 0) return -1;
        d = opendir(src);
        if (!d) return -1;
        while ((de = readdir(d)) != NULL) {
            char s[1024], t[1024];
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (snprintf(s, sizeof s, "%s/%s", src, de->d_name) >= (int)sizeof s ||
                snprintf(t, sizeof t, "%s/%s", dst, de->d_name) >= (int)sizeof t)
                continue;
            copy_tree(s, t);
        }
        closedir(d);
        return 0;
    }
    {
        int in = open(src, O_RDONLY);
        int out;
        char buf[65536];
        ssize_t n;
        if (in < 0) return -1;
        out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) { close(in); return -1; }
        while ((n = read(in, buf, sizeof buf)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(out, buf + off, (size_t)(n - off));
                if (w <= 0) { close(out); close(in); return -1; }
                off += w;
            }
        }
        close(out);
        close(in);
        return n < 0 ? -1 : 0;
    }
}

const char *mz_platform_game_exe(const char *arg) {
    static char exe[1400];
    const char *home;
    char docs[1024];
    if (arg && *arg) return arg;             /* an explicit path wins */
    home = getenv("HOME");                   /* sandbox root on iOS */
    if (!home || !*home ||
        snprintf(docs, sizeof docs, "%s/Documents", home) >= (int)sizeof docs) {
        fprintf(stderr, "[platform] cannot locate the Documents directory\n");
        return NULL;
    }

    /* 1. imported by the user: Documents/, Documents/game/ or Documents/<dir>/
     *    (all visible in the Files app, see Info.plist) */
    if (find_exe_in(docs, exe, sizeof exe)) {
        const char *why = incomplete_game_data(exe);
        if (!why) return exe;
        fprintf(stderr, "[platform] incomplete import: %s (%s)\n", why, exe);
    }

    /* 2. developer fallback: game data bundled in the app (never in release) */
    {
        const char *base = SDL_GetBasePath();   /* .../montezuma.app/ */
        if (base) {
            char src[1024], dst[1024];
            if (snprintf(src, sizeof src, "%sgame", base) < (int)sizeof src &&
                snprintf(dst, sizeof dst, "%s/game", docs) < (int)sizeof dst &&
                access(src, F_OK) == 0) {
                if (mkdir_p(dst) == 0 && copy_tree(src, dst) == 0 &&
                    find_exe_in(dst, exe, sizeof exe) &&
                    !incomplete_game_data(exe)) {
                    SDL_free((void *)base);
                    return exe;
                }
            }
            SDL_free((void *)base);
        }
    }

    /* 3. nothing there: guide the user through copying the game files, then
     *    re-check when they tap the retry button (native UIKit screen in
     *    platform/ios/mz_ios_ui.m).  The alert is attached to the same
     *    UIWindowScene as the app: SDL's message box predates UIScene. */
    for (;;) {
        const char *why = "no game data in Documents";
        fprintf(stderr, "[platform] %s (%s)\n", why, docs);
        fflush(stderr);
        if (!mz_ios_show_import_guide(docs, why)) return NULL;
        if (find_exe_in(docs, exe, sizeof exe)) {
            const char *bad = incomplete_game_data(exe);
            if (!bad) return exe;
            fprintf(stderr, "[platform] still incomplete: %s (%s)\n", bad, exe);
        }
    }
}

#endif /* MZ_IOS */
