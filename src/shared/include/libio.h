//==========================================
/// @file       libio.h
/// @brief      
//==========================================

#pragma once

#ifndef LIBIO_H
#define LIBIO_H

#define stdin 1u
#define stdout 2u
#define stderr 3u

#include "libtype.h"

void fprintf(u64 fd, const char* fmt, ...);

#endif // LIBIO_H