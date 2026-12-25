// main.c
// Implementation of Main Entry Point for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#include <direct.h>
#include <share.h>
#define mkdir(path, mode) _mkdir(path)  // windows uses _mkdir instead of mkdir
#define isatty _isatty                  // windows uses _isatty instead of isatty
#define STDIN_FILENO 0                  // stdin file descriptor on windows
#define stat _stat                      // windows stat
#define fstat _fstat                    // windows fstat
#else
#include <unistd.h>
#include <limits.h>
#include <sys/mman.h>
#endif

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "execute.h"
#include "repl.h"
#include "platform.h"
#include "commands.h"
#include "loader.h"

#define MARKER "__SINTER_BIN_PAYLOAD__"  // magic marker identifying embedded payload in binary
#define MARKER_LEN (sizeof(MARKER) - 1)  // marker byte count without the null terminator (22)
#define TRAILER_SIZE (MARKER_LEN + 4)     // payload trailer: 4-byte size + marker

// switches windows console to utf-8 and disables \n -> \r\n translation on stdout/stderr
static void setup_utf8_console(void) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);                    // tell console to decode output as utf-8
    SetConsoleCP(CP_UTF8);                          // tell console to encode input as utf-8
    _setmode(_fileno(stdout), _O_BINARY);           // disable \n -> \r\n on stdout
    _setmode(_fileno(stderr), _O_BINARY);           // disable \n -> \r\n on stderr
#endif
}

// keeps freed heap pages mapped so the next allocation burst does not page-fault them in again
static void setup_allocator(void) {
#ifdef __GLIBC__
    // explicit user settings win over these defaults
    if (getenv("GLIBC_TUNABLES") || getenv("MALLOC_TRIM_THRESHOLD_") ||
        getenv("MALLOC_TOP_PAD_") || getenv("MALLOC_MMAP_THRESHOLD_"))
        return;
    // setting any of these turns off glibc's dynamic thresholds, so set all three
    mallopt(M_MMAP_THRESHOLD, 32 * 1024 * 1024);    // large blocks still go to mmap
    mallopt(M_TRIM_THRESHOLD, 256 * 1024 * 1024);   // retain up to this much free heap top
    mallopt(M_TOP_PAD, 16 * 1024 * 1024);           // grow the heap in bigger steps
#endif
}

// reads a uint32_t in little-endian order
static uint32_t read_u32_from_file(FILE* f) {
    uint8_t buf[4];                          // byte buffer
    if (fread(buf, 1, 4, f) != 4) return 0;  // read 4 bytes or fail
    return (uint32_t)buf[0] |                // reconstruct little-endian
           ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) |
           ((uint32_t)buf[3] << 24);
}

// extracts and executes embedded bytecode from a compiled sinter binary
static int execute_embedded_bytecode(int argc, char** argv) {
    char exe_path[4096];                         // buffer for executable path
#ifdef _WIN32
    GetModuleFileNameA(NULL, exe_path, sizeof(exe_path));  // get full path of current executable
#else
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);  // read symlink to get exe path
    if (len == -1) {                                       // readlink failed
        strncpy(exe_path, argv[0], sizeof(exe_path) - 1);  // fallback to argv[0]
        exe_path[sizeof(exe_path) - 1] = '\0';             // null terminate
    } else {
        exe_path[len] = '\0';                              // null terminate the path string
    }
#endif

    FILE* f = fopen(exe_path, "rb");  // open own binary for reading
    if (!f) return -1;                // failed to open, not embedded or error
    
    fseek(f, 0, SEEK_END);            // seek to end of file
    long file_size = ftell(f);        // get total file size
    
    if (file_size < TRAILER_SIZE) {      // too small to contain embedded payload
        fclose(f);
        return -1;
    }

    fseek(f, file_size - MARKER_LEN, SEEK_SET);   // seek to marker position at end of file
    char marker[MARKER_LEN + 1] = {0};            // buffer for marker string + null
    if (fread(marker, 1, MARKER_LEN, f) != MARKER_LEN) {  // read marker
        fclose(f);
        return -1;
    }

    if (strcmp(marker, MARKER) != 0) {    // verify marker matches
        fclose(f);
        return -1;                        // marker mismatch, not an embedded binary
    }

    fseek(f, file_size - TRAILER_SIZE, SEEK_SET);       // seek to payload size field (4 bytes before marker)
    uint32_t payload_size = read_u32_from_file(f);      // read payload size

    if (payload_size == 0 || (uint64_t)payload_size > (uint64_t)(file_size - TRAILER_SIZE)) {
        fclose(f);
        return -1;
    }

    long payload_start = file_size - TRAILER_SIZE - payload_size;  // calculate start offset of payload data
    if (payload_start < 0) {                             // invalid payload start
        fclose(f);
        return -1;
    }
    
    fseek(f, payload_start, SEEK_SET);            // seek to payload start
    char* payload = (char*)malloc(payload_size);  // allocate buffer for payload
    if (!payload) {                               // allocation failed
        fclose(f);
        return -1;
    }
    
    if (fread(payload, 1, payload_size, f) != payload_size) {  // read entire payload into memory
        free(payload);                                         // clean up on read failure
        fclose(f);
        return -1;
    }
    fclose(f);  // done reading binary
    
    char temp_path[4096];                           // buffer for temporary file path
    FILE* out = NULL;                               // output stream, set by the platform-specific block
#ifdef _WIN32
    char temp_base[MAX_PATH];                       // buffer for temp directory base path
    DWORD len = GetTempPathA(MAX_PATH, temp_base);  // get system temp directory

    if (len == 0 || GetFileAttributesA(temp_base) == INVALID_FILE_ATTRIBUTES) {  // temp path invalid or unavailable
        const char* userprofile = getenv("USERPROFILE");  // fallback to user profile directory
        if (userprofile) {
            snprintf(temp_base, MAX_PATH, "%s\\AppData\\Local\\Temp", userprofile);  // use local appdata temp
            if (GetFileAttributesA(temp_base) == INVALID_FILE_ATTRIBUTES) {  // still invalid
                strcpy(temp_base, "C:\\Windows\\Temp");   // ultimate fallback to windows temp
                CreateDirectoryA(temp_base, NULL);        // ensure directory exists
            }
        } else {
            strcpy(temp_base, "C:\\Windows\\Temp");       // no userprofile, use windows temp
            CreateDirectoryA(temp_base, NULL);            // ensure directory exists
        }
    }

    // generate a name ourselves and claim it atomically with CREATE_NEW
    HANDLE h = INVALID_HANDLE_VALUE;                        // exclusive handle to the temp file
    for (int attempt = 0; attempt < 64; attempt++) {        // retry on name collision
        static LONG s_sinter_temp_counter = 0;                // process-wide, incremented atomically
        LONG counter = InterlockedIncrement(&s_sinter_temp_counter);
        snprintf(temp_path, sizeof(temp_path),
                 "%s\\sinter_bytecode_%lu_%llu_%ld.sinterc",
                 temp_base,
                 (unsigned long)GetCurrentProcessId(),
                 (unsigned long long)GetTickCount64(),
                 (long)counter);

        h = CreateFileA(temp_path,
                        GENERIC_WRITE,                  // write access
                        0,                              // no sharing: blocks delete while held
                        NULL,                           // default security
                        CREATE_NEW,                     // atomic create-or-fail
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                        NULL);
        if (h != INVALID_HANDLE_VALUE) break;               // claimed the name
        if (GetLastError() != ERROR_FILE_EXISTS) break;     // non-collision failure: give up
    }
    if (h == INVALID_HANDLE_VALUE) {                        // 64 collisions or hard error
        free(payload);
        return -1;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);  // wrap the handle as a C fd
    if (fd == -1) {                                 // fd conversion failed
        CloseHandle(h);
        DeleteFileA(temp_path);
        free(payload);
        return -1;
    }
    out = _fdopen(fd, "wb");                        // wrap the fd as a FILE*
    if (!out) {                                     // _fdopen failed
        _close(fd);                                 // closes the underlying handle too
        DeleteFileA(temp_path);
        free(payload);
        return -1;
    }
#else
    // mkstemp atomically creates the file with mode 0600 and a random suffix,
    // so no other process can pre-plant a symlink at the resulting path
    snprintf(temp_path, sizeof(temp_path), "/tmp/sinter_bytecode_XXXXXX");  // template for mkstemp
    int fd = mkstemp(temp_path);                    // atomically create and open the temp file
    if (fd == -1) {                                 // failed to create the temp file
        free(payload);
        return -1;
    }
    out = fdopen(fd, "wb");                         // wrap the fd as a FILE*
    if (!out) {                                     // fdopen failed
        close(fd);
        unlink(temp_path);
        free(payload);
        return -1;
    }
#endif

    if (fwrite(payload, 1, payload_size, out) != payload_size) {  // write payload to temp file
        fclose(out);                                // close temp file on write failure
        remove(temp_path);                          // delete partial temp file
        free(payload);                              // release payload memory
        return -1;
    }
    fclose(out);                            // close temp file
    free(payload);                          // release payload memory
    
    int exit_code = -1;                                             // reset per-call exit code
    bool ok = execute_bytecode_file(temp_path, argc, argv, false, &exit_code);  // execute the extracted bytecode

    remove(temp_path);                      // delete temporary file

    if (exit_code >= 0) return exit_code;   // os.exit() requested a specific code
    return ok ? 0 : 1;                      // return exit code based on success
}

// executes code piped from stdin
static int execute_from_stdin(void) {
    char* temp_path = NULL;                 // path to temporary file
    
#ifdef _WIN32
    struct stat st;
    if (fstat(STDIN_FILENO, &st) == 0 && st.st_size > 0) {        // get stdin size if known
        char* data = (char*)malloc(st.st_size + 1);               // allocate exact buffer
        if (!data) return 1;                                      // allocation failed
        size_t read_bytes = fread(data, 1, st.st_size, stdin);    // read all data
        data[read_bytes] = '\0';                                  // null terminate
        temp_path = platform_create_temp_file(data, read_bytes);  // write to temp file
        free(data);                                               // free buffer
    } else {
        size_t buf_size = 4096;                 // initial read buffer size
        size_t total_read = 0;                  // total bytes read from stdin
        char* data = malloc(buf_size);          // allocate initial read buffer
        if (!data) return 1;                    // allocation failed
        size_t n;
        while ((n = fread(data + total_read, 1, buf_size - total_read - 1, stdin)) > 0) {  // read stdin in chunks
            total_read += n;                               // accumulate total bytes read
            if (total_read + 4096 >= buf_size) {           // buffer nearly full, need to grow
                buf_size *= 2;                             // double buffer size
                char* new_data = realloc(data, buf_size);  // resize buffer
                if (!new_data) {                           // realloc failed
                    free(data);                            // free original buffer
                    return 1;                              // return error
                }
                data = new_data;                           // update data pointer
            }
        }
        data[total_read] = '\0';                                  // null terminate the input data
        temp_path = platform_create_temp_file(data, total_read);  // write stdin data to temp file
        free(data);                                               // free input buffer
    }
#else
    struct stat st;
    if (fstat(STDIN_FILENO, &st) == 0 && st.st_size > 0) {  // get stdin size if known
        char* data = (char*)malloc(st.st_size + 1);         // allocate exact buffer
        if (!data) return 1;                                // allocation failed
        size_t read_bytes = fread(data, 1, st.st_size, stdin);  // read all data
        data[read_bytes] = '\0';                            // null terminate
        temp_path = platform_create_temp_file(data, read_bytes);  // write to temp file
        free(data);                                         // free buffer
    } else {
        size_t buf_size = 4096;                 // initial read buffer size
        size_t total_read = 0;                  // total bytes read from stdin
        char* data = malloc(buf_size);          // allocate initial read buffer
        if (!data) return 1;                    // allocation failed
        size_t n;
        while ((n = fread(data + total_read, 1, buf_size - total_read - 1, stdin)) > 0) {  // read stdin in chunks
            total_read += n;                               // accumulate total bytes read
            if (total_read + 4096 >= buf_size) {           // buffer nearly full, need to grow
                buf_size *= 2;                             // double buffer size
                char* new_data = realloc(data, buf_size);  // resize buffer
                if (!new_data) {                           // realloc failed
                    free(data);                            // free original buffer
                    return 1;                              // return error
                }
                data = new_data;                           // update data pointer
            }
        }
        data[total_read] = '\0';                                  // null terminate the input data
        temp_path = platform_create_temp_file(data, total_read);  // write stdin data to temp file
        free(data);                                               // free input buffer
    }
#endif

    if (!temp_path) {                                         // temp file creation failed
        print_error("Cannot create temporary file");          // report error
        return 1;                                             // return error
    }
    int exit_code = -1;                                            // reset per-call exit code
    bool ok = execute_source(temp_path, "stdin", 0, NULL, false, &exit_code);  // execute the temp file as "stdin"
    platform_delete_temp_file(temp_path);                          // clean up temp file
    free(temp_path);                                               // free path string
    if (exit_code >= 0) return exit_code;                          // os.exit() requested a specific code
    return ok ? 0 : 1;                                             // return exit code based on success
}

// checks if a file has a given extension - optimized with strrchr
static bool has_extension(const char* filename, const char* ext) {
    const char* dot = strrchr(filename, '.');          // find last dot in filename
    if (!dot) return false;                            // no extension found
    return strcmp(dot, ext) == 0;                      // compare extension including dot
}

// main entry point: optimized for fast startup
int main(int argc, char** argv) {
    setup_allocator();
#ifdef _WIN32
    // a gui-subsystem build produced by "sinter build" for a ui script has no console of its own
    if (GetConsoleWindow() == NULL) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* fp;
            fp = freopen("CONOUT$", "w", stdout);  // stdout -> attached console
            (void)fp;
            fp = freopen("CONOUT$", "w", stderr);  // stderr -> attached console
            (void)fp;
            fp = freopen("CONIN$",  "r", stdin);   // stdin  -> attached console
            (void)fp;
        }
    }
#endif
    setup_utf8_console();                          // windows: switch console to utf-8, disable newline translation

    int embedded_result = execute_embedded_bytecode(argc, argv);  // try to run as embedded binary first
    if (embedded_result >= 0) {
        return embedded_result;                    // embedded payload found and executed
    }

    platform_init();                               // initialize platform-specific features

    int cmd_result = handle_commands(argc, argv);  // check for built-in commands (build, compile, etc.)
    if (cmd_result >= 0) {
        return cmd_result;                         // command handled, exit with its result
    }

    if (argc > 1) {                                // file argument provided
        const char* filename = argv[1];            // get filename
        struct stat st;
        if (stat(filename, &st) != 0) {            // check if file exists
            print_error("Cannot open file '%s'", filename);  // report error
            return 1;                              // exit immediately
        }
    }

    int result = 0;                                // default exit code

    if (argc > 1) {                                // file argument provided
        const char* filename = argv[1];            // get filename
        int exit_code = -1;                        // reset per-call exit code

        if (has_extension(filename, ".sinterc")) {   // check if bytecode file
            result = execute_bytecode_file(filename, argc, argv, true, &exit_code) ? 0 : 1;  // execute bytecode
        } else {
            result = execute_source(filename, filename, argc, argv, true, &exit_code) ? 0 : 1;  // execute source
        }
        if (exit_code >= 0) return exit_code;      // os.exit() requested a specific code
    }
    else if (!isatty(STDIN_FILENO)) {              // no file argument, read from piped stdin
        result = execute_from_stdin();
    }
    else {                                         // no file and no pipe, start interactive repl
        int repl_code = repl_run();                // repl returns -1 unless os.exit() was used
        if (repl_code >= 0) return repl_code;      // propagate os.exit() from the repl
    }

    return result;                                 // return final exit code
}