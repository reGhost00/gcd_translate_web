#pragma once
#include "codec.h"
#include "frames.h"
#include "misc.h"

#define MAC_LIKELY(expr)   __builtin_expect(!!(expr), 1)
#define MAC_UNLIKELY(expr) __builtin_expect(!!(expr), 0)
