// Host stub for fsw/PVDXosV2/src logging.h
#pragma once
#include <stdio.h>
#include <stdlib.h>
#define warning(...) ((void)0)
#define info(...) ((void)0)
#define debug(...) ((void)0)
#define event(...) ((void)0)
#define fatal(...) (fprintf(stderr, "flight fatal()\n"), abort())
