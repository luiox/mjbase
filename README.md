# mjbase

`mjbase` is a cross-class JVM bytecode analysis and transformation library built on [libjbc](https://github.com/luiox/libjbc): keys (cross-class identity), class/method/field hierarchy, call graphs and reference indexing, instruction engineering (the `asm` domain), mapping and remapping, and the pass pipeline that drives them.

The split with libjbc is deliberate: **libjbc owns one class / one method** (classfile DOM, CodeDom, CodeEditor, frame and dominator engines) while **mjbase owns cross-class concerns**. mjbase never re-implements what libjbc already provides, and never pushes global state back into libjbc.

## Build

Requires xmake 3.x and a C++17 compiler (MSVC on Windows, gcc/clang on Linux).

```sh
xmake repo --add luiox-repo https://github.com/luiox/luiox-repo.git
xmake f -p windows          # use -p linux on Linux
xmake build mjbase
```

Dependencies come from [luiox-repo](https://github.com/luiox/luiox-repo) and xrepo: libca, libjbc, libjzip, libjstr, libgarena, libjclassfile, libjstd, libjhasm, zlib, plus sqlite3 (analysis database storage) and libjdk_finder (test JDK fixtures).

### Tests

```sh
xmake f --with_tests=y
xmake build mjbase_unittest
xmake run mjbase_unittest --gtest_brief=1
```

Some cases need a JDK and `GTEST_SKIP` when one is missing. Artifacts land in the `test/` directory of the project root.

### Java decompiler

Include `mjbase/decompile/java.hpp` and call `mjbase::decompile::decompile(classBytes)` to recover Java source from one JVM classfile. The result contains UTF-8 source and a count of failed blocks. An unreadable class returns `DecompileError::InvalidClass`.

```sh
xmake build mjbase-decompile
xmake run mjbase-decompile Example.class -o Example.java
```

The CLI writes source to stdout when `-o` is omitted. A partial result keeps its source and reports the failed block count on stderr.

The decompiler uses verifier frames to recover typed Java locals, expressions and values carried across branches. It renders reducible control flow as Java conditionals, loops and switches. Irreducible edges can use a PC dispatcher over the recovered statements. A single protected range with a terminal handler can become a Java try/catch. More complex exception tables route exceptions in classfile order. Methods that cannot be lifted still get a block-by-block translation using JVM slots.

An unsupported block is marked with `/* FAILED: … */`. Its instructions come from libjhasm's method printer. If libjhasm cannot print the method or its instructions cannot be mapped to the block, the comment identifies the failure and includes the available original Code bytes. Reaching a failed block terminates that path. Unfamiliar bootstrap methods, monitor instructions and classfile-only declarations can require manual reconstruction.

## Repository layout

```
mjbase/src/mjbase/     library sources, one directory per module
mjbase/test/           unit tests (gtest)
mjbase/test_resource/  static test inputs
mjbase/doc/          design specs (RST)
test_helper/           test scaffolding (gtest integration, JDK fixtures)
```

## Conventions

- **No RTTI**: `dynamic_cast` / `typeid` are disabled; use the typed cast family
- **Types**: `ca::u32` / `ca::usize` / `Result<T, E>`; errors are `Result` values, never exceptions
- **Strings**: borrowed views are `std::string_view` over pool-resident text(no extra `std::string` storage)
- **Headers**: `"file.hpp"` within a module, `"mjbase/module/file.hpp"` across modules; `../` is forbidden
- **Comments**: Doxygen `///`; `/** */` is forbidden

See [mjbase/AGENTS.md](mjbase/AGENTS.md) for the full development conventions.

## License

[MIT](LICENSE)
