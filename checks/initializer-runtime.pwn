native change(&destination);
native check(&first, second);

stock fromPawn(&value)
{
    if (value != 0)
        return -5;
    value = 7;
    return 21;
}

main()
{
    new viaScript = fromPawn((viaScript));
    new viaNative = check(.first = (viaNative), .second = change((viaNative)));
    new selfAddr = __addressof(selfAddr);
    return viaScript == 21 && selfAddr != 0 ? viaNative : -6;
}
