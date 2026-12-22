#pragma once
#ifndef IS_ENABLED
#define IS_ENABLED(value) (value)
#endif
#define ARG_UNUSED(value) ((void)(value))
#ifndef ROUND_UP
#define ROUND_UP(x, align) ((((x) + (align) - 1) / (align)) * (align))
#endif
