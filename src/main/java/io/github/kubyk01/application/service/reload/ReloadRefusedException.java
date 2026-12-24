package io.github.kubyk01.application.service.reload;

/** The change cannot be applied to a running program; the message says why. */
public final class ReloadRefusedException extends RuntimeException {
    public ReloadRefusedException(String message) {
        super(message);
    }
}
