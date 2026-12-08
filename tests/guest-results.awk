FNR == NR {
    if ($0 ~ /^[[:space:]]+RUN\(test_[[:alnum:]_]+\);$/) {
        name = $0
        sub(/^[[:space:]]+RUN\(/, "", name)
        sub(/\);$/, "", name)
        cases[++count] = name
    }
    next
}
/!!! KERNEL PANIC !!!/ { failed = 1 }
/^LEBIRUN-TEST / { print }
/^LEBIRUN-TEST START$/ {
    if (started || complete) failed = 1
    started = 1
}
/^LEBIRUN-TEST RUN / {
    if (!started || pending || complete || $0 != "LEBIRUN-TEST RUN " cases[passed + 1])
        failed = 1
    pending = 1
}
/^LEBIRUN-TEST PASS / {
    if (!pending || $0 != "LEBIRUN-TEST PASS " cases[passed + 1]) failed = 1
    pending = 0
    passed++
}
/^LEBIRUN-TEST (FAIL|CHECK) / { failed = 1 }
/^LEBIRUN-TEST COMPLETE / {
    if (!started || pending || complete || passed != count || $0 != "LEBIRUN-TEST COMPLETE PASS")
        failed = 1
    complete = 1
}
END { exit (failed || !count || !complete) }
