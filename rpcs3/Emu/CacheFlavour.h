#pragma once

// The cache flavour of the build, shared by every on-disk cache key.
// EXCISE-BEGIN cache-flavour
// TODO(excise): level 5; the dev build's objects may contain the store hook, so
// they must never share a file name with a release object.  Release removes this
// define and the fallback below leaves the tag empty.
#define RPCS3_CACHE_FLAVOUR "-dev"
// EXCISE-END cache-flavour

#ifndef RPCS3_CACHE_FLAVOUR
#define RPCS3_CACHE_FLAVOUR ""
#endif
