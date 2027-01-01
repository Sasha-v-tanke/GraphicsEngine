#pragma once

#if defined(VMA_KHR_EXTENDED_FLAGS)
#error "VMA_KHR_EXTENDED_FLAGS must be owned by vma_config.h"
#endif

#if defined(VMA_EXTERNAL_MEMORY_WIN32)
#error "VMA_EXTERNAL_MEMORY_WIN32 must be owned by vma_config.h"
#endif

#if defined(VMA_NULLABLE)
#error "VMA_NULLABLE must be owned by vma_config.h"
#endif

#if defined(VMA_NOT_NULL)
#error "VMA_NOT_NULL must be owned by vma_config.h"
#endif

#if defined(VMA_NOT_NULL_NON_DISPATCHABLE)
#error "VMA_NOT_NULL_NON_DISPATCHABLE must be owned by vma_config.h"
#endif

#if defined(VMA_NULLABLE_NON_DISPATCHABLE)
#error "VMA_NULLABLE_NON_DISPATCHABLE must be owned by vma_config.h"
#endif

#define VMA_KHR_EXTENDED_FLAGS 0
#define VMA_EXTERNAL_MEMORY_WIN32 0
#define VMA_NULLABLE
#define VMA_NOT_NULL
#define VMA_NOT_NULL_NON_DISPATCHABLE
#define VMA_NULLABLE_NON_DISPATCHABLE
