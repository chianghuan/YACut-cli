# Preserve JNI entrypoints, callback bridges, and native-constructed SDK types.
-keep class com.yacut.sdk.YACutNative { *; }
-keep class com.yacut.sdk.YACutNative$* { *; }
-keep class com.yacut.sdk.YACutException {
    public <init>(com.yacut.sdk.YACutErrorCode, java.lang.String, int);
}
-keep class com.yacut.sdk.YACutErrorCode {
    public static com.yacut.sdk.YACutErrorCode fromCode(int);
}
-keep enum com.yacut.sdk.YACutMediaKind { *; }
-keep enum com.yacut.sdk.YACutPlayerState { *; }
-keep enum com.yacut.sdk.YACutExportState { *; }
-keep class com.yacut.sdk.YACutMediaInfo { <init>(...); }
-keep class com.yacut.sdk.YACutExportPresetInfo { <init>(...); }
-keep class com.yacut.sdk.YACutClipBounds { <init>(...); }
-keep class com.yacut.sdk.YACutPerfMetric { <init>(...); }
-keep class com.yacut.sdk.YACutPlaybackSnapshot { <init>(...); }
-keep class com.yacut.sdk.YACutExportSnapshot { <init>(...); }
-keep class com.yacut.sdk.YACutExportCheckpoint { <init>(...); }
-keep class com.yacut.sdk.YACutRuntimeEvent { <init>(...); }
-keep enum com.yacut.sdk.YACutCliExitCode { *; }
-keep class com.yacut.sdk.YACutCliResult { <init>(...); }
