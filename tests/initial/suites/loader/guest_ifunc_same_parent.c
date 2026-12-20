/* Parent depending on two libraries that both export shared_ifunc. */
extern int a_call_shared(void);
extern int b_call_shared(void);

int same_parent_call(void)
{
    return a_call_shared() * 100 + b_call_shared();
}
