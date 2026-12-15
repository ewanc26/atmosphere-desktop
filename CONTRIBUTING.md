# Contributing to atmosphere-desktop

## Project context

- Primary language: Python 3.10+ (standard library plus PyGObject)
- Default branch: main

## Before submitting changes

- Read the README, Makefile, and CI workflow before choosing commands.
- Run `make check`. If you have PyGObject and GdkPixbuf installed, the image
  tests run too; otherwise they are skipped.
- For changes to how the account is written, also run the end-to-end checks
  in `tests/e2e/` inside a throwaway VM.
- Keep commits focused and explain compatibility or operational impact.
- Open changes through a pull request with verification results.
