#!/usr/bin/env python3
"""
Generator pliku fallback.c dla GNU Ncurses w SzpontOS.
Używa systemowego narzędzia infocmp do wygenerowania wbudowanych definicji terminali
(xterm, xterm-256color, vt100, vt220, linux, ansi, screen, tmux, rxvt, unknown)
bez potrzeby posiadania zewnętrznej bazy terminfo na dysku.
"""

import sys
import subprocess
import os
import re

TERMS = ["xterm", "xterm-256color", "vt100", "vt220", "linux", "ansi", "screen", "tmux", "rxvt", "unknown"]

def generate_fallback_c(output_path):
    print(f"[*] Generowanie fallback.c do: {output_path} dla terminali: {', '.join(TERMS)}")
    
    entries_E = []
    entries_e = []
    valid_terms = []

    for term in TERMS:
        try:
            res_E = subprocess.run(["infocmp", "-E", term], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True, text=True)
            res_e = subprocess.run(["infocmp", "-e", term], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True, text=True)
            
            # Host infocmp can emit short even for xterm's 65536 pairs.
            # Only change the array declaration, never capability strings.
            clean_E, count = re.subn(
                r"^static\s+(?:short|int|NCURSES_INT2)\s+(\w+_number_data\[)",
                r"static NCURSES_INT2 \1", res_E.stdout, flags=re.MULTILINE)
            if count != 1 or not res_e.stdout.strip():
                raise ValueError("nieznany format infocmp")
            for kind, size in (("bool", "BOOLCOUNT"), ("number", "NUMCOUNT"), ("string", "STRCOUNT")):
                match = re.search(rf"\b(\w+_{kind}_data)\[\]", clean_E)
                if not match:
                    raise ValueError(f"brak tablicy {kind}")
                array = match[1]
                clean_E += (f'\n_Static_assert(sizeof({array}) / sizeof({array}[0]) == {size}, '
                            f'"incompatible infocmp: {array}");\n')
            entries_E.append((term, clean_E))
            entries_e.append((term, res_e.stdout))
            valid_terms.append(term)
            print(f"  + Wygenerowano wpis dla: {term}")
        except (subprocess.CalledProcessError, ValueError) as e:
            if term == "xterm-256color":
                sys.exit(f"[!] Wymagany wpis terminfo xterm-256color: {e}")
            print(f"  - Ostrzeżenie: Nie udało się pobrać definicji dla '{term}': {e}", file=sys.stderr)

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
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

        f.write(f"static const TERMTYPE2 fallbacks[{len(valid_terms)}] =\n{{\n")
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
    out = sys.argv[1] if len(sys.argv) > 1 else "build/third_party/ncurses/ncurses/fallback.c"
    generate_fallback_c(out)
