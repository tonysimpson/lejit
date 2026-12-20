/***************************************************************/
/***           Generic fixed-sized-blocks allocator            ***/
/***************************************************************/

#ifndef _BLOCKALLOC_H
#define _BLOCKALLOC_H

#include "psyco.h"

/* Define two functions to allocate and free items of type 'type'.
   The functions are named psyco_llalloc_[name] and psyco_llfree_[name]. */
#define BLOCKALLOC_INTERFACE(name, type)                                      \
    BLOCKALLOC_INTERN_DEF(name, type, extern)

/* Implements the required internal variables and functions.
   The allocator will reserve and subdivide blocks of the given size. */
#define BLOCKALLOC_IMPLEMENTATION(name, type, blocksize)                      \
    BLOCKALLOC_INTERN_IMPL(name, type, blocksize, /* not static */)

/* Same as the combination of the above two when the result need only
   be local to a .c source (i.e. static). */
#define BLOCKALLOC_STATIC(name, type, blocksize)                              \
    BLOCKALLOC_INTERN_DEF(name, type, static)                                 \
    BLOCKALLOC_INTERN_IMPL(name, type, blocksize, static)

#define BLOCKALLOC_INTERN_DEF(name, type, storage)                            \
    storage void **psyco_linked_list_##name;                                  \
    storage void *psyco_ll_newblock_##name(void);                             \
    static inline type *psyco_llalloc_##name(void)                            \
    {                                                                         \
        type *value;                                                          \
        if (psyco_linked_list_##name == NULL)                                 \
            value = (type *)psyco_ll_newblock_##name();                       \
        else {                                                                \
            value = (type *)psyco_linked_list_##name;                         \
            psyco_linked_list_##name = *(void **)value;                       \
        }                                                                     \
        return value;                                                         \
    }                                                                         \
    static inline void psyco_llfree_##name(type *value)                       \
    {                                                                         \
        *(void **)value = psyco_linked_list_##name;                           \
        psyco_linked_list_##name = (void **)value;                            \
    }

#define BLOCKALLOC_INTERN_IMPL(name, type, blocksize, storage)                \
    storage void **psyco_linked_list_##name = NULL;                           \
    storage void *psyco_ll_newblock_##name()                                  \
    {                                                                         \
        int block_count = (blocksize) / sizeof(type);                         \
        size_t sze = block_count * sizeof(type);                              \
        type *p;                                                              \
        type *prev = (type *)psyco_linked_list_##name;                        \
        type *block = (type *)PyMem_MALLOC(sze);                              \
        extra_assert(block_count > 0 && sizeof(type) >= sizeof(void *));      \
        if (block == NULL)                                                    \
            OUT_OF_MEMORY();                                                  \
        for (p = block + block_count; --p != block;) {                        \
            *(type **)p = prev;                                               \
            prev = p;                                                         \
        }                                                                     \
        psyco_linked_list_##name = *(void ***)prev;                           \
        return prev;                                                          \
    }
/***************************************************************/
#endif /* _BLOCKALLOC_H */
