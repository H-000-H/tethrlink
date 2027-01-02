plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
}

android {
    namespace         = "com.tethrlink"
    compileSdk        = 36
    buildToolsVersion = "37.0.0"
    ndkVersion        = "26.1.10909125"

    defaultConfig {
        applicationId = "com.tethrlink"
        minSdk        = 21
        targetSdk     = 36
        versionCode   = 10005
        versionName   = "1.0.5"
    }

    signingConfigs {
        create("release") {
            storeFile     = file(System.getenv("TETHRLINK_KEYSTORE_PATH") ?: "tethrlink-release.keystore")
            storePassword = System.getenv("TETHRLINK_KEYSTORE_PASSWORD")
            keyAlias      = "tethrlink"
            keyPassword   = System.getenv("TETHRLINK_KEY_PASSWORD")
        }
    }

    buildTypes {
        debug {
            // CI 会注入固定签名密钥（TETHRLINK_KEYSTORE_PATH），这样每次发布的
            // debug APK 签名一致，后续版本可以覆盖安装并保留配对/PSK，不会因为
            // 每次 runner 生成不同 debug keystore 而必须卸载重装丢掉数据。
            val envKeystore = System.getenv("TETHRLINK_KEYSTORE_PATH")
            if (!envKeystore.isNullOrBlank() && file(envKeystore).exists()) {
                signingConfig = signingConfigs.getByName("release")
            }
        }
        release {
            signingConfig     = signingConfigs.getByName("release")
            isMinifyEnabled   = true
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
        // SettingsActivity 的「关于」要从 BuildConfig.VERSION_NAME 读版本，
        // 不开这个开关 BuildConfig 类根本不会生成，编译直接失败。
        buildConfig = true
    }

    // libopus 解码（app/src/main/jni）：音频从裸 PCM 换 Opus 后客户端需解
    // Opus。libopus.a 由 scripts/build-opus-android.sh 预编译进 jni/libs。
    externalNativeBuild {
        cmake {
            path = file("src/main/jni/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    defaultConfig {
        externalNativeBuild {
            cmake {
                // 只带 arm64：平板是 OPD2405（arm64-v8a）。要多 ABI 就扩这里
                // 并分别预编译 libopus.a。
                abiFilters += listOf("arm64-v8a")
            }
        }
    }
}

dependencies {
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.appcompat)
    implementation(libs.material)
    implementation(libs.androidx.constraintlayout)
    // 扫码配对：embedded 版自带 CaptureActivity，省去自己写相机预览
    implementation("com.journeyapps:zxing-android-embedded:4.3.0")
    implementation(libs.kotlinx.coroutines.android)

    testImplementation("junit:junit:4.13.2")

    // Jetpack Compose
    val composeBom = platform("androidx.compose:compose-bom:2024.02.00")
    implementation(composeBom)
    androidTestImplementation(composeBom)
    
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.compose.foundation:foundation")
    implementation("androidx.compose.animation:animation")
    implementation("androidx.activity:activity-compose")
    
    debugImplementation("androidx.compose.ui:ui-tooling")
}