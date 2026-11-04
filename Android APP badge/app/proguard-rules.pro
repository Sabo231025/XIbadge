# ProGuard / R8 规则 - 吧唧 APP
# 
# 生成可发布 APK 时启用 minifyEnabled: true 以获得更小体积和代码混淆
# API Key 等敏感信息通过 DataStore 存储，不硬编码在代码中

# ========== 保留 BuildConfig 字段（避免反射/序列化问题） ==========
-keep class com.btdetails.badge.BuildConfig { *; }

# ========== OkHttp ==========
-keepattributes Signature
-keepattributes *Annotation*
-dontwarn okhttp3.**
-dontwarn okio.**

# ========== kotlinx-serialization ==========
-keepattributes *Annotation*, InnerClasses
-dontnote kotlinx.serialization.AnnotationsKt
-keepclassmembers class kotlinx.serialization.json.** {
    *** Companion;
}
-keepclasseswithmembers class kotlinx.serialization.json.** {
    kotlinx.serialization.KSerializer serializer(...);
}
-keep,includedescriptorclasses class com.btdetails.badge.**$$serializer { *; }
-keepclassmembers class com.btdetails.badge.** {
    *** Companion;
}

# ========== Coroutines ==========
-keepnames class kotlinx.coroutines.internal.MainDispatcherFactory {}
-keepnames class kotlinx.coroutines.CoroutineExceptionHandler {}
-keepclassmembernames class kotlinx.** { volatile <fields>; }

# ========== Compose ==========
-dontwarn androidx.compose.**
-keepclassmembers class androidx.compose.runtime.** { *; }

# ========== DataStore ==========
-dontwarn androidx.datastore.**

# ========== BLE / Android ==========
-keep class android.bluetooth.** { *; }
-keep class android.bluetooth.le.** { *; }

# ========== 反射/序列化保留 ==========
-keepclassmembers class * {
    @android.webkit.JavascriptInterface <methods>;
}

# Keep enums (serialization may depend on them)
-keepclassmembers enum * {
    public static **[] values();
    public static ** valueOf(java.lang.String);
}

# ========== 四大组件(由系统反射创建, 必须保留类名) ==========
# AGP 会依据 Manifest 为静态注册的组件自动生成保留规则, 但本项目还有
# 运行时动态注册的 BroadcastReceiver(配对状态监听), 明确写出更保险。
-keep public class * extends android.app.Service
-keep public class * extends android.app.Activity
-keep public class * extends android.content.BroadcastReceiver
-keep public class * extends android.service.notification.NotificationListenerService

# ========== 崩溃定位: 保留源码行号 ==========
# 缺少这两行时, release 崩溃栈全是 "Unknown Source", 线上问题无法定位。
# renamesourcefileattribute 会把真实文件名统一替换掉, 不影响行号可用性。
-keepattributes SourceFile, LineNumberTable
-renamesourcefileattribute SourceFile

# ========== OkHttp 平台实现(可选依赖, 缺失时仅警告) ==========
-dontwarn okhttp3.internal.platform.**
-dontwarn org.conscrypt.**
-dontwarn org.bouncycastle.**
-dontwarn org.openjsse.**

# ========== Coil 图片加载 ==========
-dontwarn coil3.**
