#!/usr/bin/env bash
# Exercise the Android JNI bridge with a real JVM and without the updater classes.
set -euo pipefail
cd "$(dirname "$0")/.."
java_home=${JAVA_HOME:-$(java -XshowSettings:properties -version 2>&1 | sed -n 's/^ *java.home = //p')}
case $(uname -s) in
    Darwin) jni_platform=darwin ;;
    Linux) jni_platform=linux ;;
    *) echo "The JNI test requires macOS or Linux." >&2; exit 1 ;;
esac

work=$(mktemp -d "${TMPDIR:-/tmp}/updater-jni.XXXXXXXX")
trap 'rm -r -- "$work"' EXIT
"${CC:-cc}" -std=c11 -pthread -shared -fPIC -D__ANDROID__ \
    -I"$java_home/include" -I"$java_home/include/$jni_platform" \
    blood/c/updater_jni.c tests/jni/missing_bridge.c -o "$work/missing_bridge.so"
"$java_home/bin/javac" -d "$work" tests/jni/MissingBridge.java
"$java_home/bin/java" -Xcheck:jni -cp "$work" MissingBridge "$work/missing_bridge.so"
