/*
 * mz_platform.c - see mz_platform.h.
 *
 * The copy is deliberately dumb: recursive copy, no versioning.  A first-run
 * marker would have to change whenever the game data changes; the presence of
 * the EXE in the writable copy is enough to tell "unpacked" from "not yet",
 * and deleting the app's data re-triggers the copy.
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

#endif /* mobile */

/* ======================================================================== */
/* Android: assets/game -> <internal storage>/game                          */
/* ======================================================================== */
#if defined(__ANDROID__)

#include <jni.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_system.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>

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

const char *mz_platform_game_exe(const char *arg) {
    static char dir[1024], exe[1200];
    const char *store;
    JNIEnv *env;
    jobject activity;
    AAssetManager *mgr;
    (void)arg;                               /* Android has no usable argv path */
    store = SDL_AndroidGetInternalStoragePath();
    if (!store || !*store) {
        fprintf(stderr, "[platform] SDL_AndroidGetInternalStoragePath failed\n");
        return NULL;
    }
    if (snprintf(dir, sizeof dir, "%s/game", store) >= (int)sizeof dir ||
        snprintf(exe, sizeof exe, "%s/TheTreasuresofMontezuma.exe", dir) >= (int)sizeof exe)
        return NULL;
    if (access(exe, R_OK) == 0) return exe;   /* already unpacked */
    env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    activity = (jobject)SDL_AndroidGetActivity();
    if (!env || !activity) {
        fprintf(stderr, "[platform] no JNI env / activity\n");
        return NULL;
    }
    mgr = AAssetManager_fromJava(env, activity);
    if (!mgr) {
        fprintf(stderr, "[platform] no asset manager\n");
        return NULL;
    }
    __android_log_print(ANDROID_LOG_INFO, "montezuma", "unpacking assets/game to %s", dir);
    if (asset_copy_dir(mgr, "game", dir) != 0 || access(exe, R_OK) != 0) {
        fprintf(stderr, "[platform] unpacking assets/game failed\n");
        return NULL;
    }
    __android_log_print(ANDROID_LOG_INFO, "montezuma", "game data ready at %s", dir);
    return exe;
}

#endif /* __ANDROID__ */

/* ======================================================================== */
/* iOS: <bundle>/game -> <Documents>/game                                   */
/* ======================================================================== */
#if defined(MZ_IOS)

#include <SDL2/SDL_filesystem.h>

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
    static char exe[1200];
    const char *base;
    char *pref;
    char dst[1024], src[1024];
    struct stat st;
    if (arg && *arg) return arg;             /* an explicit path wins */
    base = SDL_GetBasePath();                /* .../Montezuma.app/ */
    pref = SDL_GetPrefPath("Montezuma", "Montezuma");   /* Documents/... */
    if (!base || !pref) {
        if (pref) SDL_free(pref);
        if (base) SDL_free((void *)base);
        return NULL;
    }
    if (snprintf(dst, sizeof dst, "%sgame", pref) >= (int)sizeof dst ||
        snprintf(exe, sizeof exe, "%s/TheTreasuresofMontezuma.exe", dst) >= (int)sizeof exe ||
        snprintf(src, sizeof src, "%sgame", base) >= (int)sizeof src) {
        SDL_free(pref);
        SDL_free((void *)base);
        return NULL;
    }
    if (stat(exe, &st) != 0) {
        if (mkdir_p(dst) != 0 || copy_tree(src, dst) != 0 || stat(exe, &st) != 0) {
            fprintf(stderr, "[platform] copying bundled game data failed\n");
            SDL_free(pref);
            SDL_free((void *)base);
            return NULL;
        }
    }
    SDL_free(pref);
    SDL_free((void *)base);
    return exe;
}

#endif /* MZ_IOS */
