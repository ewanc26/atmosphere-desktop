# Contributing to atmosphere-desktop

## Project context

- Primary language: C (GLib, GIO, GTK 4, libsecret and libwolfram), built with Meson
- Default branch: main

## Before submitting changes

- Read the README, Makefile, and CI workflow before choosing commands.
- Run `make check`, which builds the C program, runs its Meson tests, and runs them
  again in an AddressSanitizer and UBSan build (`builddir-asan`).
- For changes to how the account is written, also run the end-to-end checks
  in `tests/e2e/` inside a throwaway VM.
- Keep commits focused and explain compatibility or operational impact.
- Open changes through a pull request with verification results.
