package com.anbridge.producer;

import android.content.Context;
import android.content.ContextWrapper;

/** Minimal Context for app_process (no real app). Enough for DisplayManagerGlobal
 *  .createVirtualDisplay, which mainly needs a package name. Extended lazily if a
 *  call path dereferences more. */
public final class FakeContext extends ContextWrapper {
    public static final String PACKAGE_NAME = "com.android.shell";
    private static final FakeContext INSTANCE = new FakeContext();
    public static FakeContext get() { return INSTANCE; }
    private FakeContext() { super(null); }

    @Override public String getPackageName() { return PACKAGE_NAME; }
    @Override public String getOpPackageName() { return PACKAGE_NAME; }
    @Override public Context getApplicationContext() { return this; }
}
