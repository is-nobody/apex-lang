<div align="center">
  <picture>
    <img alt="Sinter" src="resources/sinter-language-logo.svg" width="75%">
  </picture>
</div>

---

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![Sinter Version](https://img.shields.io/badge/Sinter-27.03-blue)](https://github.com/is-nobody/sinter-language)
![Available](https://img.shields.io/badge/Available-Windows%20%7C%20macOS%20%7C%20Linux-red)

This is the official repository for [Sinter](https://github.com/is-nobody/sinter-language) language.

## Why Sinter?
- **Simplicity:** Clean, indentation-based syntax with no braces or semicolons. Designed to be readable and easy to learn.

- **Built-in Power:** Comes with a comprehensive standard library (`os`, `sys`, `math`, `string`, `table`, `random`, `json`, `xml`, `csv`, `base`, `regex`, `crypto`, `zip`, `datetime`, `network`, `ui`) out of the box.

- **Performance:** Fast by design — a register-based VM, NaN-boxing, and an x86-64 JIT compiler, all written in C.

- **Bundle Binaries:** Use `sinter build` to compile your source and bundle it with the interpreter into a single standalone executable.

## Quick Start
### Install Sinter
Download the Sinter language from [GitHub releases](https://github.com/is-nobody/sinter-language/releases), then run `sinter version`.

### Build from Source
If you want to build the **bleeding-edge** version directly from the repository:

```bash
git clone https://github.com/is-nobody/sinter-language.git
cd sinter-language

cmake -S . -B build/ -DCMAKE_BUILD_TYPE=Release
cmake --build build/ --parallel
```

### Writing a Tool in Sinter
A small utility that reads a file, counts words, and prints a report:

```sinter
import os
import regex
import table

function count_words(text)
    words = regex.find_all("\\S+", text)
    return table.size(words)

arg = os.args[1]
content = os.read(arg)

if content == none
    os.output("Cannot read {arg}")
else
    total = count_words(content)
    os.output("Words in {arg}: {total}")
```

Save it as `count.sinter`, run it:

```bash
sinter count.sinter readme.md
```

Or build it into a standalone executable:

```bash
sinter build count.sinter
./count_x86-64_linux readme.md
```

No project setup, no manifest, no dependency tree. From a single script to a full project — one command, one binary.

## Documentation
Each of the documents explains variables, data types, operators, control flow, functions, imports, and built-in libraries.

- **[Sinter: Pain-Free Programming](resources/Sinter_Pain-Free_Programming.md)** — Excellent for beginners in programming, with a detailed explanation of each topic.
- **[Sinter Express Course for Developers](resources/EC_fDevelopers.md)** — Excellent for developers, offering minimal and clear coverage of each topic.
- **[Library Reference](resources/Library_Reference.md)** — The standard library, module by module.
- **[Sinter UI Library Reference](resources/UI_Reference.md)** — Complete guide to Sinter’s native UI module.
- **[Sinter Embedding in C/C++](resources/Sinter_Embed.md)** — Excellent for C/C++ developers, covering the embedding API, the value stack, calling Sinter from C and C from Sinter, and the rules and restrictions of embedding.

## Getting Help
See [Issues](https://github.com/is-nobody/sinter-language/issues) for bug reports and feature requests.

## Contributing
Sinter is created and maintained by one person, but contributions are welcome!

Please see [contributing](contributing.md) and remember about [Code of Conduct](code_of_conduct.md)

## License
Sinter is distributed under the terms of the **MIT license**.

See [license](license) for details.