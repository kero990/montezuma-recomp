/*
 * mz_platform.h - the little that differs between launch environments.
 *
 * A desktop run is given the path of the installed game EXE (argv[1]); its
 * directory is the process cwd and maps to guest C:.
 *
 * Mobile builds ship no game data (the packages contain only the port, the
 * game files are copyrighted and huge).  The user imports the game once:
 *   Android: first-run folder picker (SAF) copies the game into the app's
 *            external files directory (<external>/game), or the user pushes
 *            it there by hand; the launcher boots it from there.
 *   iOS:     the user copies the game into the app's Documents folder (Files
 *            app / Finder file sharing); the launcher boots it in place.
 * A bundled game/ (APK assets or app bundle) is still honoured as a developer
 * fallback, but CI and release builds do not include one.
 */
#ifndef MZ_PLATFORM_H
#define MZ_PLATFORM_H

/* Return the path of the game EXE the launcher should boot.
 *
 * `arg` is argv[1] (may be NULL when the platform passes no path).
 * Desktop hosts return `arg` unchanged.
 * Android: checks <external files>/game/ then <internal files>/game/; if the
 * EXE is missing, asks the user to pick the game folder (blocks the SDL
 * thread until the copy finishes or the user cancels).
 * iOS: checks Documents/, Documents/game/ and one level of subdirectories;
 * shows a message explaining how to import if nothing is found.
 * Returns NULL when the game data is not available. */
const char *mz_platform_game_exe(const char *arg);

/* Android: forward the process's stdout/stderr (all the desktop-oriented
 * fprintf diagnostics and crash traces) to logcat under the "montezuma" tag,
 * so `adb logcat -s montezuma` shows them.  No-op on desktop and iOS. */
void mz_platform_log_init(void);

#endif /* MZ_PLATFORM_H */
