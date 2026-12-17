The files in here should stay as is.

Musl has its own copy of `env/secure_getenv.c` but it references the `libc.secure` global variable which we do not have.

`env/clearenv.c` keeps glibc's behavior: it does not free the strings in the
environment. Musl's version frees the strings its `setenv()` allocated, which
breaks glibc-built programs that keep pointers to them across `clearenv()`.
