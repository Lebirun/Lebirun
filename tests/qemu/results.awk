function reject(reason) {
    if (!failed) print "Guest result: " reason > "/dev/stderr"
    failed = 1
}

FNR == NR {
    if ($0 ~ /^[[:space:]]+RUN\(test_[[:alnum:]_]+\);$/ ||
        (!installed && $0 ~ /^[[:space:]]+RUN_LIVE\(test_[[:alnum:]_]+\);$/) ||
        (installed && $0 ~ /^[[:space:]]+RUN_INSTALLED\(test_[[:alnum:]_]+\);$/)) {
        name = $0
        sub(/^[[:space:]]+RUN[A-Z_]*\(/, "", name)
        sub(/\);$/, "", name)
        cases[++count] = name
    }
    next
}
/!!! KERNEL PANIC !!!/ { reject("kernel panic") }
/^LEBIRUN-TEST START$/ {
    if (started || complete) reject("unexpected START")
    started = 1
}
/^LEBIRUN-TEST RUN / {
    if (!started || pending || complete || $0 != "LEBIRUN-TEST RUN " cases[passed + 1])
        reject("expected RUN " cases[passed + 1] ", got " $0)
    pending = 1
}
/^LEBIRUN-TEST CPUS / {
    if (!pending || complete || topology ||
        cases[passed + 1] != "test_scheduler_cpu_affinity" ||
        $0 != "LEBIRUN-TEST CPUS " cpus)
        reject("expected " cpus " active CPU(s) during test_scheduler_cpu_affinity, got " $0)
    topology = 1
}
/^LEBIRUN-TEST PASS / {
    if (!pending || $0 != "LEBIRUN-TEST PASS " cases[passed + 1])
        reject("expected PASS " cases[passed + 1] ", got " $0)
    pending = 0
    passed++
}
/^LEBIRUN-TEST (FAIL|CHECK) / { reject($0) }
/^LEBIRUN-TEST COMPLETE / {
    if (!started || pending || complete || passed != count || $0 != "LEBIRUN-TEST COMPLETE PASS")
        reject("unexpected completion after " passed "/" count " guest checks")
    complete = 1
}
END {
    if (!count) reject("no guest checks in the manifest")
    if (!complete) reject("guest did not report completion")
    if (!topology) reject("guest did not report its CPU count")
    if (failed) exit 1
    printf "Verified %d guest checks\n", count
}
