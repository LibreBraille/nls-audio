# Adds commands to a stock keymap, in the eReader (_NLSBR20) model only.
# Additive: existing bindings are never changed.
#
#   awk -v additions=FILE -f keymap.awk keymap_baker.xml > out
#
# Each line of FILE is "context<TAB>create<TAB>command", where command is a
# whole <command .../> element. Commands go before the closing tag of their
# context; a context with create 1 that the model lacks is added before
# </model>. A command whose id the context already has is left out. Exits 1,
# with no guarantee about the output, when the model or a context to extend is
# missing, or when a shortcut and state are already bound in that context.

function attribute(line, name,    start, rest) {
    start = index(line, " " name "=\"")
    if (!start) return ""
    rest = substr(line, start + length(name) + 3)
    return substr(rest, 1, index(rest, "\"") - 1)
}

function binding(line,    state) {
    state = attribute(line, "state")
    return attribute(line, "shortcut") "/" (state == "" ? "pressed" : state)
}

function add(context,    i, line, id) {
    for (i = 1; i <= count[context]; i++) {
        line = commands[context, i]
        id = attribute(line, "id")
        if ((context SUBSEP "id" SUBSEP id) in seen) continue
        if ((context SUBSEP "key" SUBSEP binding(line)) in seen) {
            print "keymap.awk: " binding(line) " is already bound in " context > "/dev/stderr"
            failed = 1
        }
        print "\t\t\t" line
    }
    done[context] = 1
}

BEGIN {
    FS = "\t"
    while ((getline line < additions) > 0) {
        if (line == "" || substr(line, 1, 1) == "#") continue
        split(line, field, "\t")
        if (field[1] == "" || (field[2] != "0" && field[2] != "1") || field[3] !~ /^<command .*\/>$/) {
            print "keymap.awk: bad addition: " line > "/dev/stderr"
            failed = 1
            exit 1
        }
        if (!(field[1] in count)) order[++contexts] = field[1]
        commands[field[1], ++count[field[1]]] = field[3]
        creates[field[1]] = creates[field[1]] || field[2] == "1"
    }
    close(additions)
    if (!contexts) { print "keymap.awk: no additions" > "/dev/stderr"; failed = 1; exit 1 }
    FS = " "
}

# state: 0 before the model, 1 inside it, 2 after it.
state == 0 && index($0, "<model id=\"_NLSBR20\">") { state = 1; print; next }

state == 1 && index($0, "</model>") {
    for (i = 1; i <= contexts; i++)
        if (creates[order[i]] && !done[order[i]]) {
            print "\t\t<context id=\"" order[i] "\">"
            add(order[i])
            print "\t\t</context>"
        }
    state = 2; print; next
}

state == 1 && current == "" {
    for (i = 1; i <= contexts; i++)
        if (!done[order[i]] && index($0, "<context id=\"" order[i] "\">")) {
            current = order[i]
            break
        }
    print; next
}

state == 1 && current != "" && index($0, "<command ") {
    seen[current, "id", attribute($0, "id")]
    seen[current, "key", binding($0)]
}

state == 1 && current != "" && index($0, "</context>") {
    add(current)
    current = ""
    print; next
}

{ print }

END {
    if (failed) exit 1
    if (state != 2) { print "keymap.awk: no _NLSBR20 model" > "/dev/stderr"; exit 1 }
    for (i = 1; i <= contexts; i++)
        if (!done[order[i]]) { print "keymap.awk: no context " order[i] > "/dev/stderr"; exit 1 }
}
