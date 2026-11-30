plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
    alias(libs.plugins.kotlin.serialization)
    alias(libs.plugins.detekt)
}

android {
    namespace = "com.btdetails.badge"
    compileSdk {
        version = release(36) {
            minorApiLevel = 1
        }
    }

    defaultConfig {
        applicationId = "com.btdetails.badge"
        // 兼容 Android 9 (Pie) 及以上，覆盖 ~95% 活跃设备
        minSdk = 28
        targetSdk = 36
        versionCode = 5
        versionName = "1.3.0"

        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"

        // DashScope API Key：可通过编译期注入覆盖（如不设置则走设置页）
        buildConfigField(
            "String",
            "DASHSCOPE_API_KEY",
            "\"${project.findProperty("DASHSCOPE_API_KEY") ?: ""}\""
        )
    }

    buildTypes {
        release {
            // 开启 R8: 此前为 false, 发布包可被完整反编译, 协议常量、云端 API
            // 地址与调用逻辑全部裸奔。保留规则见 proguard-rules.pro。
            // 注意: 混淆只在 release 生效, 改动后必须用 assembleRelease 验证,
            // 否则序列化/反射相关的崩溃要到线上才会暴露。
            isMinifyEnabled = true
            // P5.2: 配合 R8 同步开启资源收缩, 消除 lint NotShrinkingResources
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    buildFeatures {
        compose = true
        buildConfig = true
    }
    kotlin {
        compilerOptions {
            jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
        }
    }
    packaging {
        resources {
            excludes += "/META-INF/{AL2.0,LGPL2.1}"
        }
    }
    // P5.2: lint 分级治理 — error 必须清零; 以下咨询类提示属刻意决策/延后项, 降为 informational 防噪音:
    //  - OldTargetApi / AndroidGradlePluginVersion: 版本升级统一随真机验证阶段评估, 不追预览版
    //  - GradleDependency / NewerVersionAvailable: 依赖升级咨询, 刻意锁定当前稳定版本组合
    //  - SelectedPhotoAccess: PhotoPicker 优先设计 (API 33+), READ_MEDIA_IMAGES 仅为低版本回退, Android 14 部分相册授权随真机阶段跟进
    lint {
        informational += setOf(
            "OldTargetApi",
            "AndroidGradlePluginVersion",
            "GradleDependency",
            "NewerVersionAvailable",
            "SelectedPhotoAccess"
        )
    }
}

dependencies {
    implementation(libs.androidx.appcompat)
    implementation(libs.androidx.core.ktx)
    implementation(libs.material)
    implementation(libs.androidx.core.splashscreen)

    // Lifecycle
    implementation(libs.lifecycle.runtime.ktx)
    implementation(libs.lifecycle.service)
    implementation(libs.lifecycle.viewmodel.ktx)

    // Coroutines
    implementation(libs.kotlinx.coroutines.android)

    // DataStore (替代 SharedPreferences 存 API Key / 设备 MAC)
    implementation(libs.datastore.preferences)

    // Compose
    implementation(platform(libs.compose.bom))
    implementation(libs.compose.ui)
    implementation(libs.compose.ui.graphics)
    implementation(libs.compose.ui.tooling.preview)
    implementation(libs.compose.material3)
    implementation(libs.compose.material.icons.extended)
    implementation(libs.activity.compose)
    implementation(libs.lifecycle.viewmodel.compose)
    implementation(libs.coil.compose)
    // GIF 预处理：AnimatedGifEncoder（Glide gifencoder 模块），上传前压平透明底/圆屏裁切
    implementation(libs.glide.gifencoder)
    debugImplementation(libs.compose.ui.tooling)

    // 网络：OkHttp（通义 DashScope HTTP / WebSocket）
    // 注：未引入 logging-interceptor —— 本工程不使用 HttpLoggingInterceptor，
    // 保留它只会在误开时把 Authorization/API Key 打进 logcat。
    implementation(libs.okhttp)

    // 序列化：DashScope API JSON
    implementation(libs.kotlinx.serialization.json)

    // 测试
    testImplementation(libs.junit)
    androidTestImplementation(libs.androidx.junit)
    androidTestImplementation(libs.androidx.espresso.core)
}

// P5.2: detekt 静态分析（默认规则 + config/detekt/detekt.yml 调优, maxIssues=0）
detekt {
    buildUponDefaultConfig = true
    config.setFrom(files("$rootDir/config/detekt/detekt.yml"))
    parallel = true
}
