#ifndef ACCLAIM_PAGER_H
#define ACCLAIM_PAGER_H
#include "runtime.h"

void acclaim_check_executable_mapping(Runtime *, unsigned index);
bool acclaim_resolve_address(Runtime *, uint32_t, size_t, bool, uint32_t *);
#endif
