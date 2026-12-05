int total(int *values, int count)
{
    int result = 0;
    int i = 0;
    while (i < count) {
        result = result + *(values + i);
        i = i + 1;
    }
    return result;
}
