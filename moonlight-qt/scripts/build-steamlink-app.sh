BUILD_CONFIG="release"
QT_514_COMMIT="609d4aaccb503298e7fa9cef45e0ddc4c4afd63c"

fail()
{
	echo "$1" 1>&2
	exit 1
}

if [ "$STEAMLINK_SDK_PATH" == "" ]; then
  fail "You must set STEAMLINK_SDK_PATH to build for Steam Link"
fi

BUILD_ROOT=$PWD/build
SOURCE_ROOT=$PWD
BUILD_FOLDER=$BUILD_ROOT/build-$BUILD_CONFIG
DEPLOY_FOLDER=$BUILD_ROOT/deploy-$BUILD_CONFIG
INSTALLER_FOLDER=$BUILD_ROOT/installer-$BUILD_CONFIG

if [ -n "$CI_VERSION" ]; then
  VERSION=$CI_VERSION
else
  # §REVIEW-1215 SV-R084：去掉 CR（CRLF 檢出的 version.txt 會讓產物檔名夾一個 \r）；比照 build-appimage-native.sh
  VERSION=$(tr -d '\r\n' < "$SOURCE_ROOT/app/version.txt") || fail "Unable to read version.txt"
fi

echo Cleaning output directories
rm -rf "$BUILD_FOLDER"  # §REVIEW-1215 R084：加引號——路徑含空白時不會把前半段當成另一個目錄刪掉（腳本其餘部分仍不支援含空白的路徑）
rm -rf "$DEPLOY_FOLDER"
rm -rf "$INSTALLER_FOLDER"
mkdir $BUILD_ROOT
mkdir $BUILD_FOLDER
mkdir $DEPLOY_FOLDER
mkdir $INSTALLER_FOLDER

echo Initializing Steam Link SDK
source $STEAMLINK_SDK_PATH/setenv.sh || fail "SL SDK initialization failed!"

echo Configuring the project
pushd $BUILD_FOLDER
qmake $SOURCE_ROOT/moonlight-qt.pro QMAKE_CFLAGS_ISYSTEM= || fail "Qmake failed!"
popd

echo Compiling Moonlight in $BUILD_CONFIG configuration
pushd $BUILD_FOLDER
make -j$(nproc) $(echo "$BUILD_CONFIG" | tr '[:upper:]' '[:lower:]') || fail "Make failed!"
popd

echo Creating app bundle
mkdir -p $DEPLOY_FOLDER/steamlink/apps/moonlight/bin
# §REVIEW-1215 SV-R084：不修——app.pro 的 TARGET 已是 viplestream，這裡的 app/moonlight 不存在、一定停在「Binary copy failed!」。
# 改名要連同 app/deploy/steamlink/moonlight.sh 的 ./bin/moonlight 一起改，而且要有 Steam Link SDK 與實機才驗得了；Steam Link 不是發佈目標。
cp $BUILD_FOLDER/app/moonlight $DEPLOY_FOLDER/steamlink/apps/moonlight/bin/ || fail "Binary copy failed!"
cp $SOURCE_ROOT/app/deploy/steamlink/* $DEPLOY_FOLDER/steamlink/apps/moonlight/ || fail "Metadata copy failed!"
pushd $DEPLOY_FOLDER
zip -r $INSTALLER_FOLDER/Moonlight-SteamLink-$VERSION.zip . || fail "Zip failed!"
popd

echo Build completed