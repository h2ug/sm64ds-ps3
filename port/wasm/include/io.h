/* MSVC <io.h> for the wasm32 build: POSIX underneath. */
#ifndef PORT_WASM_IO_H
#define PORT_WASM_IO_H
#include <unistd.h>
#include <fcntl.h>
#define _access access
#define _unlink unlink
#define _close close
#define _read read
#define _write write
#define _lseek lseek
#define _isatty isatty
#define _O_RDONLY O_RDONLY
#define _O_WRONLY O_WRONLY
#define _O_RDWR O_RDWR
#define _O_CREAT O_CREAT
#define _O_TRUNC O_TRUNC
#define _O_BINARY 0
#define _O_TEXT 0
#endif
