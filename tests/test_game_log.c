/* The game's log as the crash watch writes it (src/launcher.c, src/log_lines.h): this program starts
 * itself the way a player's start does, without a console, and the start after that plays the game. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#undef MessageBoxA
#define MessageBoxA(...) (++messages, IDNO)
#endif
static int messages;
#include "../src/launcher.c"

/* The prepared image's key: 64 digits. */
#define KEY "0000000000000000" "1111111111111111" "2222222222222222" "3333333333333333"

/* What the launcher needs of the rest of the program. */
int prepare_image(const char *game_dir, const char *destination, const char *key, int any_build) {
    (void)game_dir; (void)destination; (void)key; (void)any_build;
    return 1;
}
int prepare_server_elf(const char *game_dir, const char *destination) { (void)game_dir; (void)destination; return 0; }
int prepare_source_key(const char *game_dir, char key[GOLF_SOURCE_KEY], int any_build) {
    (void)game_dir; (void)any_build;
    snprintf(key, GOLF_SOURCE_KEY, "%s", KEY);
    return 0;
}
int prepare_boot_complete(const char *path) { return exists(path); }
int prepare_isa_complete(const char *path) { return exists(path); }
bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *message, SDL_Window *parent) {
    (void)flags; (void)title; (void)message; (void)parent;
    return ++messages != 0;
}
bool SDL_InitSubSystem(SDL_InitFlags flags) { (void)flags; return false; }
void SDL_QuitSubSystem(SDL_InitFlags flags) { (void)flags; }
void SDL_PumpEvents(void) {}
void SDL_Delay(Uint32 ms) { (void)ms; }
int SDL_GetAtomicInt(SDL_AtomicInt *a) { return a->value; }
int SDL_SetAtomicInt(SDL_AtomicInt *a, int v) { const int old = a->value; a->value = v; return old; }
void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback callback, void *data, SDL_Window *parent, const char *folder, bool many) {
    (void)callback; (void)data; (void)parent; (void)folder; (void)many;
}

#define ROOT "out/game-log-test-data"

static void put(const char *path, const char *text, size_t size) {
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(text, 1, size, file) == size);
    fclose(file);
}
static char *text_of(const char *path) {
    static char text[1 << 21];
    FILE *file = fopen(path, "r");
    assert(file);
    text[fread(text, 1, sizeof text - 1, file)] = 0;
    fclose(file);
    return text;
}
/* Every line that is not empty has its time; returns how many there are. */
static int timed_lines(const char *text) {
    static const char shape[] = "dddd-dd-dd dd:dd:dd.ddd - ";
    int lines = 0;
    for (const char *line = text; *line; line = strchr(line, '\n') + 1) {
        assert(strchr(line, '\n'));
        if (*line == '\n') continue;
        for (size_t i = 0; i < sizeof shape - 1; ++i) assert(shape[i] == 'd' ? line[i] >= '0' && line[i] <= '9' : line[i] == shape[i]);
        ++lines;
    }
    return lines;
}

/* The game: what it prints and how it ends come from GAME_LOG_TEST. */
static void play(void) {
    const char *how = getenv("GAME_LOG_TEST");
    printf("first line\n");
    fprintf(stderr, "from ");
    fprintf(stderr, "stderr\n\n");
    if (!strcmp(how, "restart")) {
        set_env("GAME_LOG_TEST", "quit");
#ifdef _WIN32
        STARTUPINFOA startup = {.cb = sizeof startup, .dwFlags = STARTF_USESTDHANDLES,
                                .hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE), .hStdError = GetStdHandle(STD_ERROR_HANDLE)};
        PROCESS_INFORMATION next;
        assert(CreateProcessA(NULL, GetCommandLineA(), NULL, NULL, TRUE, 0, NULL, NULL, &startup, &next));
        TerminateProcess(GetCurrentProcess(), 0);
#else
        execv("/proc/self/exe", (char *[]){(char *)"game", (char *)"--data-dir", (char *)ROOT, NULL});
#endif
    }
    if (!strcmp(how, "burst")) for (int i = 0; i < 20000; ++i) printf("line %d of many\n", i);
    if (!strcmp(how, "crash")) {
        printf("cut off");
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 0xC0000005);
#else
        raise(SIGKILL);
#endif
    }
    exit(0);
}

/* One start by the player, to its end. */
static void start(const char *how, const char *logging) {
    set_env("GAME_LOG_TEST", how);
    set_env("RESOGUN_LOGGING", logging);
#ifdef _WIN32
    char line[PATH_CHARS * 2], self[PATH_CHARS];
    GetModuleFileNameA(NULL, self, sizeof self);
    snprintf(line, sizeof line, "\"%s\" --data-dir " ROOT, self);
    STARTUPINFOA startup = {.cb = sizeof startup};
    PROCESS_INFORMATION player;
    assert(CreateProcessA(NULL, line, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &startup, &player));
    assert(WaitForSingleObject(player.hProcess, 30000) == WAIT_OBJECT_0);
    CloseHandle(player.hThread);
    CloseHandle(player.hProcess);
#else
    const pid_t pid = fork();
    if (!pid) {
        assert(freopen("/dev/null", "w", stdout) && freopen("/dev/null", "w", stderr));
        execl("/proc/self/exe", "game", "--data-dir", ROOT, (char *)NULL);
        _exit(9);
    }
    waitpid(pid, NULL, 0);
#endif
}

#define LOG ROOT "/log/everybodys-golf.log"

/* The one crash log there is, removed after it was read. */
static char *crash_log(void) {
    const time_t now = time(NULL);
    for (int back = 0; back < 30; ++back) {
        const time_t then = now - back;
        char path[PATH_CHARS], stamp[32];
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&then));
        snprintf(path, sizeof path, ROOT "/log/crash-%s.log", stamp);
        if (!exists(path)) continue;
        char *text = text_of(path);
        remove(path);
        return text;
    }
    return NULL;
}

static void pieces(void) {
    GolfLog log = {tmpfile(), 0};
    if (!log.file) return; /* no temporary folder */
    static const char *const parts[] = {"one", " line\r", "\n\n", "two\nthree\r\nfo", "ur"};
    for (size_t i = 0; i < sizeof parts / sizeof *parts; ++i) golf_log_write(&log, parts[i], strlen(parts[i]));
    golf_log_end(&log);
    golf_log_end(&log);
    rewind(log.file);
    char text[512];
    text[fread(text, 1, sizeof text - 1, log.file)] = 0;
    fclose(log.file);
    assert(timed_lines(text) == 4);
    assert(strstr(text, " - two\n") && strstr(text, " - three\n") && strstr(text, " - four\n"));
}

int main(int argc, char **argv) {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR); /* a failed assert ends the test, without a message box */
#endif
    if (argc > 1) {
        const int status = launcher_start(&argc, &argv);
        if (status != LAUNCH_RUN) return status;
        play();
    }
    pieces();
#ifdef _WIN32
    FreeConsole(); /* the starts below find none to print to, as from the desktop */
#endif
    char path[PATH_CHARS];
    static const char *const folders[] = {"out", ROOT, ROOT "/dump", ROOT "/game", ROOT "/game/image-1", ROOT "/save", ROOT "/log"};
    for (size_t i = 0; i < sizeof folders / sizeof *folders; ++i) new_directory(folders[i]);
    remove(LOG);
    for (int n = 1; n < 6; ++n) { snprintf(path, sizeof path, ROOT "/log/everybodys-golf.%d.log", n); remove(path); }
    static const char paths[] = "[paths]\ngame=dump\nimage=image-1\nkey=" KEY "\n";
    put(ROOT "/paths.ini", paths, sizeof paths - 1);
    put(ROOT "/dump/eboot.bin", "", 0);
    put(ROOT "/game/image-1/boot-linked.bin", "", 0);
    put(ROOT "/game/image-1/isa-rewrite.bin", "", 0);
    put(ROOT "/game/image-1/eboot.elf", "", 0);
    char content[28] = "RGCONT01";
    put(ROOT "/game/image-1/content.bin", content, sizeof content);
    put(ROOT "/save/settings.ini", "logging=0\n", 10);

    /* A normal end: the log stays, with a time in front of every line. */
    start("quit", "1");
    char *text = text_of(LOG);
    assert(timed_lines(text) >= 2 && strstr(text, " - first line\n") && strstr(text, " - from stderr\n\n"));
    assert(!crash_log());

    /* The next start keeps it as .1; nothing of a long burst is lost. */
    start("burst", "1");
    text = text_of(LOG);
    assert(timed_lines(text) >= 20002 && strstr(text, " - line 0 of many\n") && strstr(text, " - line 19999 of many\n"));
    assert(strstr(text_of(ROOT "/log/everybodys-golf.1.log"), " - first line\n"));

    /* A game that restarts itself goes on in the same log. */
    start("restart", "1");
    text = text_of(LOG);
    char *first = strstr(text, " - first line\n");
    assert(first && strstr(first + 1, " - first line\n"));

    /* A crash: the log and its copy hold everything up to the crash, cut-off line and exit code included. */
    start("crash", "1");
    timed_lines(text_of(LOG));
    text = crash_log();
    assert(text && timed_lines(text) && strstr(text, " - cut off\n") && strstr(text, " - Launcher: the game ended with exit code "));

    /* Logging off, here from settings.ini: nothing stays of a normal end, a crash leaves its log. */
    start("quit", "");
    assert(!exists(LOG) && !crash_log());
    start("crash", "");
    assert(!exists(LOG));
    text = crash_log();
    assert(text && strstr(text, " - first line\n") && strstr(text, " - cut off\n") && strstr(text, " - Launcher: the game ended"));

    /* Four older logs stay, no more. */
    for (int i = 0; i < 6; ++i) start("quit", "1");
    assert(exists(LOG) && exists(ROOT "/log/everybodys-golf.4.log") && !exists(ROOT "/log/everybodys-golf.5.log"));
    puts("game log: ok");
    return 0;
}
