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

Include `mjbase/decompile/java.hpp` and call `mjbase::decompile::decompile(classBytes)` to recover Java source from one JVM classfile. The result contains UTF-8 source and a count of blocks that were retained as Jasm. An unreadable class returns `DecompileError::InvalidClass`.

```sh
xmake build mjbase-decompile
xmake run mjbase-decompile Example.class -o Example.java
```

The CLI writes source to stdout when `-o` is omitted. A partial result keeps its source and reports the failed block count on stderr.

The output uses JVM local slots, an operand stack and a Java `while`/`switch` dispatcher. Exception handlers run in classfile order. Each block that cannot be translated is preserved in a `/* FAILED: … */` comment and execution stops if it reaches that block. Output is intended for inspection and recompiles for supported source shapes. Classfile-only declarations, unfamiliar bootstrap methods and monitor instructions may require manual reconstruction.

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
