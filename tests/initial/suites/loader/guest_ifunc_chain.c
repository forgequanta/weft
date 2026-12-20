/* Chain-of-34-libraries fixture (task 5.4). Libraries 0..31 forward calls to
 * the next library; library 32 calls the leaf's IFUNC through an external
 * relocation; leaf 33 defines the IFUNC returning 33. */
#define WEFT_CAT2(a, b) a##b
#define WEFT_CAT(a, b) WEFT_CAT2(a, b)

#ifdef WEFT_CHAIN_LEAF
static int chain_leaf_impl(void)
{
    return 33;
}

static void *chain_leaf_resolver(void)
{
    return (void *)chain_leaf_impl;
}

int chain_leaf_ifunc(void) __attribute__((ifunc("chain_leaf_resolver")));
#elif defined(WEFT_CHAIN_CALL_IFUNC)
extern int chain_leaf_ifunc(void);

int WEFT_CAT(chain_call_, WEFT_CHAIN_INDEX)(void)
{
    int (*volatile fn)(void) = chain_leaf_ifunc;
    return fn();
}
#else
extern int WEFT_CAT(chain_call_, WEFT_CHAIN_NEXT)(void);

int WEFT_CAT(chain_call_, WEFT_CHAIN_INDEX)(void)
{
    return WEFT_CAT(chain_call_, WEFT_CHAIN_NEXT)();
}
#endif
