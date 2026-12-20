.class public final LDispatch;
.super LBase;
.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, LBase;-><init>()V
    return-void
.end method
.method public static b()Ljava/lang/Object;
    .registers 1
    const-string v0, "static"
    return-object v0
.end method
.method public static main([Ljava/lang/String;)V
    .registers 4
    new-instance v0, LDispatch;
    invoke-direct {v0}, LDispatch;-><init>()V
    sget-object v1, Ljava/lang/System;->out:Ljava/io/PrintStream;
    invoke-interface {v0}, LContract;->b()Ljava/lang/Object;
    move-result-object v2
    invoke-virtual {v1,v2}, Ljava/io/PrintStream;->println(Ljava/lang/Object;)V
    invoke-virtual {v0}, LBase;->b()Ljava/lang/Object;
    move-result-object v0
    if-ne v0, v2, :failed
    invoke-static {}, LDispatch;->b()Ljava/lang/Object;
    move-result-object v0
    const-string v2, "static"
    if-ne v0, v2, :failed
    const-string v0, "INTERFACE_DISPATCH_OK"
    invoke-virtual {v1,v0}, Ljava/io/PrintStream;->println(Ljava/lang/Object;)V
    return-void
    :failed
    new-instance v0, Ljava/lang/AssertionError;
    invoke-direct {v0}, Ljava/lang/AssertionError;-><init>()V
    throw v0
.end method
