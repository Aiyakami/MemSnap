$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

# Local toolchain (shared with Android Studio projects):
#   SDK  : D:\tools\android\SDK   (platforms 35+, NDK 28.2.13676358, cmake 3.22.1)
#   JDK  : D:\Software\AndroidStudio\jbr (Java 21)
#   Grad : wrapper dist cache 9.5.0
$env:JAVA_HOME = 'D:\Software\AndroidStudio\jbr'
$env:PATH = "$env:JAVA_HOME\bin;$env:PATH"
$env:ANDROID_HOME = 'D:\tools\android\SDK'
$env:ANDROID_SDK_ROOT = 'D:\tools\android\SDK'
$Gradle = Join-Path $env:USERPROFILE '.gradle\wrapper\dists\gradle-9.5.0-bin\bvnork1r7n8i6kp5cnkibsc9q\gradle-9.5.0\bin\gradle.bat'
if (!(Test-Path $Gradle)) { throw "gradle 9.5.0 dist not found: $Gradle" }

$KeyStoreDir = Join-Path $Root 'keystore'
$KeyStore = Join-Path $KeyStoreDir 'uires-release.jks'
$StorePass = 'uires123'
$KeyAlias = 'uires'
$KeyPass = 'uires123'

New-Item -ItemType Directory -Force $KeyStoreDir | Out-Null
if (!(Test-Path $KeyStore)) {
    keytool -genkeypair -v -keystore $KeyStore -storepass $StorePass -keypass $KeyPass -alias $KeyAlias -keyalg RSA -keysize 2048 -validity 36500 -dname "CN=MemSnap, OU=Dev, O=Dev, L=Local, ST=Local, C=US"
}

& $Gradle -p $Root :app:assembleRelease -PmemsnapCompat=true `
  "-PRELEASE_STORE_FILE=$KeyStore" `
  "-PRELEASE_STORE_PASSWORD=$StorePass" `
  "-PRELEASE_KEY_ALIAS=$KeyAlias" `
  "-PRELEASE_KEY_PASSWORD=$KeyPass"

$DistDir = Join-Path $Root 'dist'
New-Item -ItemType Directory -Force $DistDir | Out-Null
Copy-Item -Force (Join-Path $Root 'app\build\outputs\apk\release\app-release.apk') (Join-Path $DistDir 'MemSnap-compat-release.apk')
Get-FileHash (Join-Path $DistDir 'MemSnap-compat-release.apk') -Algorithm SHA256
