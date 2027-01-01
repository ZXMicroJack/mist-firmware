#ifndef ZIP_H
#define ZIP_H
#include <stdint.h>
#define ZIP_OK 0
#define ZIP_NOT_FOUND -1
#define ZIP_UNSUPPORTED -2
#define ZIP_BAD_FORMAT -3
int ZIP_Extract(const char *filename);
#endif
#ifndef ZIP_H
#define ZIP_H
#include <stdint.h>
int ZIP_Extract(const char *filename);
int ZIP_ExtractEx(const char *filename, uint32_t want_crc, int has_want_crc);
#endif
