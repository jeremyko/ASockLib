# Getting started

There are four ways to get asock. After that, try the [example](../../README.md), or the
[samples](https://github.com/jeremyko/ASockLib/blob/master/sample/readme.md) for every kind of server and client.

## Option 1: Including the source code directly in your project

This is a header-only library, so you can just add the asock folder
to your project include directory.

```
cp -r asock your_include_path/.
```

## Option 2: Using CMake FetchContent

Add below code to your CMake file

```
include(FetchContent)
fetchcontent_declare(
    asock
    GIT_REPOSITORY https://github.com/jeremyko/ASockLib
    GIT_TAG        2d25b3b1706c427f9c6def66184b407f9b99ea2e #2.5.0
)
fetchcontent_makeavailable(asock)
```

## Option 3: Using [vcpkg](https://github.com/microsoft/vcpkg)

```
vcpkg install asock
```

With TLS, this also installs OpenSSL:

```
vcpkg install asock[tls]
```

## Option 4: Installing locally using CMake

The test code has a [googletest](https://github.com/google/googletest) dependency.
If you are simply installing asock, no test code compilation is required.
The sample code has no dependencies (except for TLS), but is not required for asock installation.
That's why `-DJEREMYKO_ASOCK_BUILD_TESTS=OFF`
and `-DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF` are used.

```
mkdir build
cd build
cmake .. -DJEREMYKO_ASOCK_BUILD_TESTS=OFF -DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF
sudo make install
```

## Use it with CMake

With FetchContent (option 2):

```
target_link_libraries(yours PRIVATE asock::asock)
```

Once installed with option 3 or 4:

```
find_package(asock CONFIG REQUIRED)
target_link_libraries(yours PRIVATE asock::asock)
```

For TLS, see [Encryption](tls.md).
