$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

# Local toolchain (shared with Android Studio projects):
#   SDK  : D:\tools\android\SDK   (platforms 35+, NDK 28.2.13676358, cmake 3.22.1)
#   JDK  : D:\Software\AndroidStudio\jbr (Java 21)
#   Grad : wrapper dist cache 9.5.0
$env:JAVA_HOME = 'D:\Software\AndroidStudio\jbr'
$env:ANDROID_HOME = 'D:\tools\android\SDK'
$env:ANDROID_SDK_ROOT = 'D:\tools\android\SDK'
$Gradle = Join-Path $env:USERPROFILE '.gradle\wrapper\dists\gradle-9.5.0-bin\bvnork1r7n8i6kp5cnkibsc9q\gradle-9.5.0\bin\gradle.bat'
if (!(Test-Path $Gradle)) { throw "gradle 9.5.0 dist not found: $Gradle" }

& $Gradle -p $Root :app:assembleDebug
