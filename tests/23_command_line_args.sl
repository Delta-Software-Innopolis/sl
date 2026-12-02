routine main(n : integer) =
    print_integer(n)
end

routine demo(a : integer, b : real, flag : boolean) : integer =
    if flag then
        print_integer(a)
    else
        print_real(b)
    end
    return 0
end
