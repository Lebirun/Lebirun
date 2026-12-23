function kernel_path(path, candidate) {
    sub(/:[0-9]+([[:space:]].*)?$/, "", path)
    do {
        if (path in files) return path
        candidate = "kernel/" path
        if (candidate in files) return candidate
    } while (sub(/^[^/]*\//, "", path))
    return ""
}

FILENAME == ARGV[1] {
    files[$0] = ++total
    order[total] = $0
    next
}

FILENAME == ARGV[2] {
    if ($0 ~ /^0x[[:xdigit:]]+$/) {
        address = tolower(substr($0, 3))
    } else {
        path = kernel_path($0)
        if (path && !(address in source)) {
            source[address] = path
            linked[path]++
            resolved++
        }
    }
    next
}

FILENAME == host_file {
    host[$0] = 1
    combined = 1
    next
}

$1 in source && !seen[$1]++ { entered[source[$1]]++ }

END {
    if (!resolved) {
        print "Kernel C file coverage requires source line information in the kernel ELF."
        exit combined ? 1 : 0
    }
    header = combined ? "\tHost exercised" : ""
    printf "Kernel C file\tLinked symbol entries\tObserved symbol entries%s\n", header > report
    for (i = 1; i <= total; i++) {
        path = order[i]
        if (linked[path]) linked_files++
        if (entered[path]) hit_files++
        if (host[path] || entered[path]) union++
        exercised = combined ? (host[path] ? "\tyes" : "\tno") : ""
        printf "%s\t%d\t%d%s\n", path, linked[path], entered[path], exercised > report
    }
    printf "%d/%d kernel C files with observed guest symbol entries (%d identifiable in this kernel)\n", hit_files, total, linked_files
    if (combined) printf "%d/%d kernel C files exercised by host or guest\n", union, total
    printf "Guest C file coverage report saved at %s\n", report
}
