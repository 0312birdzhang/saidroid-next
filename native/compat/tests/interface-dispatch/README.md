# Inherited interface dispatch (API 28)

`Base` implements `Contract.b()` with a final instance method. `Dispatch`
declares a static method with the same name and descriptor. This DEX shape
cannot be expressed directly in Java source. When extending the superclass
interface table, ART must search only declared virtual methods, not static
or private methods. The inherited entry must continue to point to `Base.b`.

Assemble on the build host from the repository root (smali 2.4):

```sh
smali assemble -a 28 -o classes.dex native/compat/tests/interface-dispatch
jar cf contract.jar classes.dex
```

Run in a temporary directory on the phone containing `contract.jar`:

```sh
/home/art/current/bin/dalvikvm -cp "$PWD/contract.jar" Dispatch
```

Expect `instance` then `INTERFACE_DISPATCH_OK`. The affected runtime prints
`static` and throws `AssertionError`. The test also checks that `invoke-static`
still calls the subclass method.
