BEGIN {
    print ".section .lke_exports,\"a\",@progbits"
    print ".p2align 2"
}

$2 ~ /^[Uwv]$/ && !seen[$1]++ {
    symbol = $1
    if (symbol !~ /^[A-Za-z_][A-Za-z0-9_.$]*$/) {
        print "LKE: unsupported import name: " symbol > "/dev/stderr"
        exit 1
    }

    print ".long 1f - ."
    print ".long " symbol " - ."
    print ".pushsection .rodata.lke_names,\"a\",@progbits"
    print "1: .asciz \"" symbol "\""
    print ".popsection"
}
