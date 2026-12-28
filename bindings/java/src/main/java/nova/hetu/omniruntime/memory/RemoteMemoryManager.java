package nova.hetu.omniruntime.memory;

import nova.hetu.omniruntime.OmniLibs;
import nova.hetu.omniruntime.utils.OmniRuntimeException;

/** UB pool lifecycle, telemetry and explicitly owned named shared-memory objects. */
public final class RemoteMemoryManager {
    /** Only a failed writer that has not published a descriptor may fall back on this exception. */
    public static final class SharedMemoryUnavailableException extends OmniRuntimeException {
        public SharedMemoryUnavailableException(String message) { super(message); }
    }

    /** Creation failed and the unpublished SDK object still requires cleanup; never silently fallback. */
    public static final class SharedMemoryCleanupException extends IllegalStateException {
        public SharedMemoryCleanupException(String message) { super(message); }
        private SharedMemoryCleanupException(String message, Throwable cause) {
            super(message != null ? message : "Unpublished shared-memory cleanup pending", cause);
        }
    }

    static { OmniLibs.load(); }
    private RemoteMemoryManager() {}

    public static boolean needsShutdownOnExit() { return needsShutdownOnExitNative(); }
    private static native boolean needsShutdownOnExitNative();

    /** Whether the loaded native library was built with UB support. Does not initialize the SDK. */
    public static native boolean isRemoteMemorySupported();
    /** Bind the publisher to the positive process budget shared with native tasks (no SDK init). */
    public static native void configureTaskUbPool(long bytes);
    public static native String getRemoteMemoryStatsSummary();
    public static native long getBorrowedMemory();
    public static native long getOrdinaryBorrowedMemory();
    public static native long getOrdinaryLiveMemory();

    /** Creator-only cleanup before publishing any descriptor; never use for a live broadcast. */
    public static native boolean releaseUnpublishedSharedMemory(String name);
    public static native long getPendingSharedMemoryCleanupBytes();
    public static native boolean retryPendingSharedMemoryCleanup();
    public static native String allocateSharedMemory(long bytes);
    public static native boolean unmapSharedMemory(String name);
    /** Creator releases only after every consumer has acknowledged completion. */
    public static native boolean releaseSharedMemory(String name);
    /** Terminal JVM shutdown: blocks new allocations, joins background worker, and finalizes. */
    public static native boolean shutdownUbsMemForExit();
}
