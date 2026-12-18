[![Build Status](https://github.com/pqrs-org/cpp-osx-iokit_hid_manager/workflows/CI/badge.svg)](https://github.com/pqrs-org/cpp-osx-iokit_hid_manager/actions)
[![License](https://img.shields.io/badge/license-Boost%20Software%20License-blue.svg)](https://github.com/pqrs-org/cpp-osx-iokit_hid_manager/blob/main/LICENSE.md)

# cpp-osx-iokit_hid_manager

A reliable alternative of IOHIDManager.

## Requirements

cpp-osx-iokit_hid_manager depends the following classes.

- [pqrs::cf::number](https://github.com/pqrs-org/cpp-cf-number)
- [pqrs::gsl](https://github.com/pqrs-org/cpp-gsl)
- [pqrs::hid](https://github.com/pqrs-org/cpp-hid)
- [pqrs::osx::iokit_service_monitor](https://github.com/pqrs-org/cpp-osx-iokit_service_monitor)

## Install

Copy `include/pqrs` and `vendor/vendor/include` directories into your include directory.
Compile and link `vendor/vendor/src/pqrs/osx/autorelease_pool/PQRSOSXAutoreleasePoolImpl.m` without ARC.

## Refreshing vendored dependencies

Run the following command from the repository root.

```shell
make -C vendor update
```
