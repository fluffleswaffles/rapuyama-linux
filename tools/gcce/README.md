# Symbian toolchain

e6bfix and the other Symbian parts need GCCE 4.6.3 (Sourcery CodeBench Lite 2012.03-42). The [`Dockerfile`](../../Dockerfile) downloads and checks it, so you normally don't have to do anything here.

To build without the container, get `Compilers.zip` from the [Internet Archive](https://archive.org/details/symbian_dev) and unpack the Linux archive in it:

```sh
cd tools/gcce
tar -xjf gcce-linux.tar.bz2
arm-2012.03/bin/arm-none-symbianelf-gcc --version
```

```text
gcce-linux.tar.bz2  27961234 bytes
sha256 b341215df8732fc0d39054b6946efb30ba1eea806adfe8fe299290d6d7c0ac74
```
