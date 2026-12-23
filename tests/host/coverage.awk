BEGIN { FS = ":" }

FNR == NR {
    files[++file_count] = $0
    kernel_file[$0] = 1
    next
}

$2 + 0 == 0 && $3 == "Source" {
    path = $0
    sub(/^[^:]*:[^:]*:Source:/, "", path)
    next
}

kernel_file[path] && $2 + 0 > 0 && $1 !~ /^[[:space:]]*-[[:space:]]*$/ {
    line = $2 + 0
    if (!((path, line) in counted)) {
        counted[path, line] = 1
        instrumented[path]++
    }
    if ($1 + 0 > 0 && !((path, line) in hit)) {
        hit[path, line] = 1
        covered[path]++
    }
}

END {
    print "Host coverage by instrumented kernel C file"
    for (i = 1; i <= file_count; i++) {
        path = files[i]
        if (!instrumented[path]) continue
        printf "  %4d/%-4d %s\n", covered[path], instrumented[path], path
        if (hits != "" && covered[path]) print path > hits
        instrumented_files++
        covered_files += covered[path] > 0
        covered_lines += covered[path]
        instrumented_lines += instrumented[path]
    }
    printf "%d/%d kernel C files exercised\n", covered_files, file_count
    printf "%d kernel C files outside host instrumentation\n", file_count - instrumented_files
    printf "%d/%d lines exercised in the instrumented files\n", covered_lines, instrumented_lines
    if (!instrumented_lines) exit 1
}
