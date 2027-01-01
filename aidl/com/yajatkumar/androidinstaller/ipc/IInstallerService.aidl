package com.yajatkumar.androidinstaller.ipc;

import com.yajatkumar.androidinstaller.ipc.InstallerLogChunk;
import com.yajatkumar.androidinstaller.ipc.InstallerStatus;

/**
 * Private, installer-product-only Binder contract.
 *
 * The service must authorize the caller by UID and SELinux domain.
 * No cancellation API is provided because interrupting partition writes is unsafe.
 */
interface IInstallerService {
    /**
     * Starts one installation after validating the target. Returns a unique operation ID.
     * Throws ServiceSpecificException when another/uncertain operation blocks a new start.
     */
    String startInstall(in String targetDisk);

    /** Returns the durable current operation, including after app reconnect. */
    InstallerStatus getCurrentStatus();

    /** Returns a status snapshot for the requested operation ID. */
    InstallerStatus getStatus(in String operationId);

    /** Reads a bounded log chunk; maxBytes must be clamped by the service. */
    InstallerLogChunk readLog(in String operationId, long offset, int maxBytes);
}
