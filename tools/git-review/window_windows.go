package main

import (
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"syscall"

	webview "github.com/jchv/go-webview2"
	"github.com/jchv/go-webview2/webviewloader"
	"golang.org/x/sys/windows"
)

func configureGit(cmd *exec.Cmd) {
	// git status и cat-file не должны открывать консоль поверх окна при каждом сохранении.
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: windows.CREATE_NO_WINDOW}
}

func showStartupError(err error) {
	text, _ := windows.UTF16PtrFromString(err.Error())
	title, _ := windows.UTF16PtrFromString("Git Review")
	if _, e := windows.MessageBox(0, text, title, windows.MB_OK|windows.MB_ICONERROR); e != nil {
		log.Printf("Окно ошибки: %v", e)
	}
}

func runWindow(title, url string) error {
	version, err := webviewloader.GetInstalledVersion()
	if err != nil {
		return fmt.Errorf("не удалось проверить Microsoft Edge WebView2 Runtime: %w", err)
	}
	if version == "" {
		return errors.New("для Git Review установите Microsoft Edge WebView2 Runtime (Evergreen, x64)")
	}
	cache, err := os.UserCacheDir()
	if err != nil {
		return err
	}
	user32 := windows.NewLazySystemDLL("user32.dll")
	if ok, _, err := user32.NewProc("SetProcessDPIAware").Call(); ok == 0 {
		log.Printf("Масштабирование окна: %v", err)
	}
	view := webview.NewWithOptions(webview.WebViewOptions{
		WindowOptions: webview.WindowOptions{Title: title, Width: 1360, Height: 860},
		AutoFocus:     true, DataPath: filepath.Join(cache, "Git Review", "WebView2"),
	})
	if view == nil {
		return errors.New("не удалось создать окно WebView2")
	}
	defer view.Destroy()
	log.Printf("WebView2 %s", version)
	user32.NewProc("ShowWindow").Call(uintptr(view.Window()), windows.SW_MAXIMIZE)
	view.Navigate(url)
	view.Run()
	return nil
}
