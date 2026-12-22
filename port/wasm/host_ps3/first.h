/* port/wasm/host_ps3/first.h -- the first start of a package that brings nothing of the game (first.c). */
#ifndef PORT_WASM_FIRST_H
#define PORT_WASM_FIRST_H

/* Before anything reads the game's files, in a program for everybody (PS3_PUBLIC, build.py --public). Asks for the language (it goes
   into settings.json as "Language", which the game reads: hal/message_boot.cpp), finds the player's cartridge dump and makes the folder root ready to play from; does nothing where all that is there already.
   0: the player wants to leave. */
int first_start(const char *root);

#endif
