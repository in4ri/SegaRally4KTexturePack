"""Embed a text file as a C string constant: embed.py <in> <out.h> <NAME>"""
import sys
src, out, name = sys.argv[1:4]
text = open(src, encoding="utf-8").read()
lines = ['"' + l.replace("\\", "\\\\").replace('"', '\\"') + '\\n"' for l in text.splitlines()]
with open(out, "w", encoding="utf-8") as f:
    f.write(f"/* generated from {src} by embed.py */\nstatic const char {name}[] =\n" + "\n".join(lines) + ";\n")
