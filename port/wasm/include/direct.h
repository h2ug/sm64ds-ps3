/* MSVC <direct.h> for the wasm32 build. */
#ifndef PORT_WASM_DIRECT_H
#define PORT_WASM_DIRECT_H
#include <sys/stat.h>
#include <unistd.h>
#define _mkdir(p) mkdir((p), 0777)
#define _rmdir rmdir
#define _getcwd getcwd
#define _chdir chdir
#endif
