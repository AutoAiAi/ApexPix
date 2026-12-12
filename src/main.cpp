#include "viewer_app.h"

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR cmdLine, int) {
    return ViewerApp::Get().Run(hInst, cmdLine);
}