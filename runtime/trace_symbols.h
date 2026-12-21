/*
 * trace_symbols.h - LAA_TRACE_SYMBOLS: log every call to chosen game functions, named as in the game's symbol table
 * (for debugging).
 */
#ifndef TRACE_SYMBOLS_H
#define TRACE_SYMBOLS_H

#include "nso_loader.h"

void trace_symbols_init(const GameImage *img);

#endif
