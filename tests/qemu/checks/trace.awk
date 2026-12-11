FNR == NR {
    symbols[$1] = 1
    next
}

/^Trace [0-9]+:/ {
    split($0, trace, "[][]")
    split(trace[2], fields, "/")
    pc = tolower(fields[2])
    if (pc in symbols) {
        print pc
        delete symbols[pc]
    }
}
