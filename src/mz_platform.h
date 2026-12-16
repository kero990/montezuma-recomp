/*
 * mz_platform.h - the little that differs between launch environments.
 *
 * A desktop run is given the path of the installed game EXE (argv[1]); its
 * directory is the process cwd and maps to guest C:.  Android and iOS keep
 * the game data read-only inside the APK / app bundle, so the data is copied
 * to a writable directory once, and the launcher boots the copy from there.
 */
#ifndef MZ_PLATFORM_H
#define MZ_PLATFORM_H

/* Return the path of the game EXE the launcher should boot.
 *
 * `arg` is argv[1] (may be NULL when the platform passes no path).
 * Desktop hosts return `arg` unchanged.
 * Android: unpacks assets/game/ into <internal storage>/game/ on first use
 * (the game writes its saves and Options.ini into its own directory).
 * iOS: copies <bundle>/game/ into <Documents>/game/ on first use.
 * Returns NULL when the game data could not be prepared. */
const char *mz_platform_game_exe(const char *arg);

#endif /* MZ_PLATFORM_H */
