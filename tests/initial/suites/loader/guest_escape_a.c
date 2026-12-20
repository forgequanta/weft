extern int weft_escape_block(void);

int escape_a_work(void)
{
    int r = weft_escape_block();
    return r + 1;
}
