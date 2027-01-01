package com.yajatkumar.androidinstaller.ipc;

parcelable InstallerStatus {
    String operationId;
    String state;
    int percent;
    String message;
    int exitCode;
    boolean workerAlive;
    long logOffset;
}
