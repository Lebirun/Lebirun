function reject(reason) {
    if (!failed) print "Guest benchmark: " reason > "/dev/stderr"
    failed = 1
}

function duration(ns) {
    if (ns >= 1000000000) return sprintf("%.2f s", ns / 1000000000)
    if (ns >= 1000000) return sprintf("%.2f ms", ns / 1000000)
    if (ns >= 1000) return sprintf("%.2f us", ns / 1000)
    return sprintf("%.2f ns", ns)
}

function grouped(digits,    tail, split_at) {
    while (length(digits) > 3) {
        split_at = length(digits) - 3
        tail = "," substr(digits, split_at + 1) tail
        digits = substr(digits, 1, split_at)
    }
    return digits tail
}

FNR == NR {
    if ($0 ~ /^[[:space:]]+RUN_BENCH\([[:alnum:]_]+, [1-9][0-9]*, "[^"]+"\);$/) {
        entry = $0
        sub(/^[[:space:]]+RUN_BENCH\(/, "", entry)
        sub(/"\);$/, "", entry)
        split(entry, parts, /, "/)
        split(parts[1], fields, ", ")
        names[++count] = fields[1]
        iterations[count] = fields[2]
        labels[count] = parts[2]
        if (length(labels[count]) > width) width = length(labels[count])
    }
    next
}
/!!! KERNEL PANIC !!!/ { reject("kernel panic") }
/^LEBIRUN-TEST (FAIL|CHECK) / { reject($0) }
/^LEBIRUN-BENCH START$/ {
    if (started) reject("unexpected START")
    started = 1
}
/^LEBIRUN-BENCH RUN / {
    if (!started || pending || complete || measured == count ||
        $0 != "LEBIRUN-BENCH RUN " names[measured + 1])
        reject("unexpected workload " $0)
    pending = 1
}
/^LEBIRUN-BENCH RESULT / {
    if (!pending || NF != 5 || $3 != names[measured + 1] ||
        $4 != iterations[measured + 1] || $5 !~ /^[1-9][0-9]*$/) {
        reject("invalid result " $0)
        next
    }
    elapsed[++measured] = $5
    pending = 0
}
/^LEBIRUN-BENCH COMPLETE$/ {
    if (!started || pending || complete || measured != count) reject("unexpected completion")
    complete = 1
}
END {
    if (!count) reject("no workloads in the manifest")
    if (!complete) reject("guest did not report completion")
    if (failed) exit 1
    if (width < length("Workload")) width = length("Workload")
    printf "\n  %-*s  %12s  %12s  %14s\n", width, "Workload", "Iterations", "Total time", "Per iteration"
    print "workload\titerations\telapsed_ns\tns_per_iteration\taccelerator\tvcpus\tmemory_mib" > report
    for (i = 1; i <= count; i++) {
        average = elapsed[i] / iterations[i]
        printf "  %-*s  %12s  %12s  %14s\n", width, labels[i], grouped(iterations[i]),
               duration(elapsed[i]), duration(average)
        printf "%s\t%s\t%s\t%.2f\t%s\t%s\t%s\n", names[i], iterations[i], elapsed[i],
               average, accel, cpus, memory > report
    }
    print ""
}
