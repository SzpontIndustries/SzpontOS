#!/usr/bin/env python3
"""Validate the freshly compiled SzpontOS terminfo database and emit fallback.c."""

import sys
import subprocess
import os
import re

def generate_fallback_c(infocmp, database, terms):
    output_path = os.path.join(database, "fallback.c")

    def dump(term, *options):
        # -A reads the exact file, without falling through to host search paths.
        return subprocess.check_output([infocmp, "-A", database, *options, term], text=True)

    entry = dump("xterm-256color", "-1", "-x")
    for name, expected in (("colors", 256), ("pairs", 65536)):
        match = re.search(rf"^\s*{name}#(0x[0-9a-fA-F]+|[0-9]+),", entry, re.MULTILINE)
        if not match or int(match[1], 0) != expected:
            sys.exit(f"{database}: xterm-256color requires {name}#{expected}")
    if not re.search(r"^\s*XM=.+,", entry, re.MULTILINE):
        sys.exit(f"{database}: xterm-256color missing extended XM capability")

    entries_E = []
    entries_e = []

    for term in terms:
        try:
            res_E = dump(term, "-E")
            res_e = dump(term, "-e")
            
            # Host infocmp can emit short even for xterm's 65536 pairs.
            # Only change the array declaration, never capability strings.
            clean_E, count = re.subn(
                r"^static\s+(?:short|int|NCURSES_INT2)\s+(\w+_number_data\[)",
                r"static NCURSES_INT2 \1", res_E, flags=re.MULTILINE)
            if count != 1 or not res_e.strip():
                raise ValueError("nieznany format infocmp")
            for kind, size in (("bool", "BOOLCOUNT"), ("number", "NUMCOUNT"), ("string", "STRCOUNT")):
                match = re.search(rf"\b(\w+_{kind}_data)\[\]", clean_E)
                if not match:
                    raise ValueError(f"brak tablicy {kind}")
                array = match[1]
                clean_E += (f'\n_Static_assert(sizeof({array}) / sizeof({array}[0]) == {size}, '
                            f'"incompatible infocmp: {array}");\n')
            entries_E.append((term, clean_E))
            entries_e.append((term, res_e))
            print(f"  + Wygenerowano wpis dla: {term}")
        except ValueError as e:
            sys.exit(f"{database}: {term}: {e}")

    with open(output_path, "w") as f:
        f.write("/* Wygenerowano automatycznie dla SzpontOS ncurses */\n")
        f.write("#include <curses.priv.h>\n")
        f.write("#include <tic.h>\n\n")
        f.write('_Static_assert(sizeof(NCURSES_INT2) == sizeof(*((TERMTYPE2 *)0)->Numbers) '
                '&& sizeof(NCURSES_INT2) >= 4, "ncursesw requires extended numbers");\n')

        for term, code in entries_E:
            f.write(f"/* === Terminfo definition for: {term} === */\n")
            f.write(code)
            f.write("\n\n")

        f.write(f"static const TERMTYPE2 fallbacks[{len(terms)}] =\n{{\n")
        for i, (term, code) in enumerate(entries_e):
            comma = "," if i > 0 else " "
            f.write(f"\t{comma} /* {term} */\n")
            f.write(code)
        f.write("};\n\n")

        f.write("""NCURSES_EXPORT(const TERMTYPE2 *)
_nc_fallback2 (const char *name GCC_UNUSED)
{
    const TERMTYPE2 *tp;

    if (!name || !*name) return NULL;

    for (tp = fallbacks;
         tp < fallbacks + sizeof(fallbacks)/sizeof(TERMTYPE2);
         tp++) {
        if (_nc_name_match(tp->term_names, name, "|")) {
            return tp;
        }
    }
    return NULL;
}

#if NCURSES_EXT_NUMBERS
#undef _nc_fallback
NCURSES_EXPORT(const TERMTYPE *)
_nc_fallback (const char *name)
{
    const TERMTYPE2 *tp = _nc_fallback2(name);
    const TERMTYPE *result = 0;
    if (tp != 0) {
        static TERMTYPE temp;
        _nc_export_termtype2(&temp, tp);
        result = &temp;
    }
    return result;
}
#endif
""")

    print(f"[OK] Wygenerowano pomyślnie {output_path} ({os.path.getsize(output_path)} bajtów).")

if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(f"usage: {sys.argv[0]} INFOCMP TERMINFO_DIR TERM[,TERM...]")
    try:
        generate_fallback_c(sys.argv[1], sys.argv[2], sys.argv[3].split(","))
    except (OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"[ERR] {error}")
