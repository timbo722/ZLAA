/*
 * pylaunch.c - the "python" program used when the phone builds the game code (host/builder.c runs it).
 * Android only lets an app run programs from its library folder, and that folder only holds files named lib*.so.
 * So this program is packed as libpylaunch.so: a small launcher that uses the official Python for Android
 * (libpython3.x.so, next to it). Python's standard library is unpacked from the APK into the folder PYTHONHOME names.
 */
#include <Python.h>

int main(int argc, char **argv) {
    return Py_BytesMain(argc, argv);
}
