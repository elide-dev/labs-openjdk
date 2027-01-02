# Elide LabsJDK 25.7

This branch builds the full JVM from LabsJDK `jvmci-25.7-b28`. The
`elide-25.7.x` branch provides the separate GC library.

In JVMCI builds, HotSpot assigns stable identity hashes to class mirrors,
newly interned strings and their backing arrays by default. An existing
identity hash always wins. Ordinary objects retain normal JVM behavior.
These hashes can collide and do not guarantee reproducible image builds.

To opt out, pass either or both switches after `-XX:+UnlockExperimentalVMOptions`.

- `-XX:-JVMCIUseStableClassIdentityHashCodes` disables the class policy.
- `-XX:-JVMCIUseStableInternedStringHashes` disables the string and array policy.

After replacing the VM in an existing SDK, regenerate its CDS archive
with `bin/java -Xshare:dump` using the same hash switches as the application.
With an incompatible archive, `-Xshare:auto` starts without sharing and
`-Xshare:on` rejects startup. Use `-Xshare:off` with an explicit
`-XX:JVMCIClassIdentityHashCodeFile=...` mapping.

# Welcome to OpenJDK 25 Updates!

The JDK 25 Updates project uses two GitHub repositories.
Updates are continuously developed in the repository [jdk25u-dev](https://github.com/openjdk/jdk25u-dev). This is the repository usually targeted by contributors.
The [jdk25u](https://github.com/openjdk/jdk25u) repository is used for rampdown of the update releases of jdk25u and only accepts critical changes that must make the next release during rampdown. (You probably do not want to target jdk25u).

For more OpenJDK 25 updates specific information such as timelines and contribution guidelines see the [project wiki page](https://wiki.openjdk.org/display/JDKUpdates/JDK+25u/).


For build instructions please see the
[online documentation](https://openjdk.org/groups/build/doc/building.html),
or either of these files:

- [doc/building.html](doc/building.html) (html version)
- [doc/building.md](doc/building.md) (markdown version)

See <https://openjdk.org/> for more information about the OpenJDK
Community and the JDK and see <https://bugs.openjdk.org> for JDK issue
tracking.
