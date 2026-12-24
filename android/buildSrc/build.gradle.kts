buildscript {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
    dependencies {
        // Direct implementation coordinate: the app already resolves the same
        // Kotlin Gradle Plugin, while the JVM plugin marker is not cached.
        classpath("org.jetbrains.kotlin:kotlin-gradle-plugin:2.1.20")
    }
}

apply(plugin = "org.jetbrains.kotlin.jvm")

repositories {
    mavenCentral()
}

dependencies {
    add("implementation", gradleApi())
    add("testImplementation", "junit:junit:4.13.2")
}
