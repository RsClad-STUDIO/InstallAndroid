package com.yajatkumar.androidinstaller.ipc;

parcelable InstallerLogChunk {
    byte[] data;
    long nextOffset;
    boolean eof;
}
