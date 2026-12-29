// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// Primitive handles only. The C transport test substitutes every IOKit
// call and uses the production rn_uapi.h for all selectors and messages.
#include <stddef.h>
#include <stdint.h>
typedef uint32_t io_service_t, io_connect_t, task_t;
typedef int kern_return_t;
#define MACH_PORT_NULL 0u
#define kIOReturnUnsupported (-1)
#define mach_task_self() ((task_t)42)
