routine factorial(n: integer): integer =
    if n <= 1 then
        return 1
    else
        return n * factorial(n - 1)
    end
end

type NumArray = array [10] integer

routine main() =
    var nums : NumArray
    for i in 3..6 loop
        nums[i - 3] := factorial(i)
    end
    print_integer(nums[2] / nums[1])
end

