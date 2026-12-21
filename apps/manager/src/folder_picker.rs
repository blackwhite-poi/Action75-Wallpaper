use eframe::egui;
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use std::{
    ffi::OsString,
    os::windows::ffi::{OsStrExt, OsStringExt},
    path::PathBuf,
    sync::mpsc,
    thread,
};
use windows::{
    Win32::{
        Foundation::{ERROR_CANCELLED, HWND},
        System::Com::{
            CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED, COINIT_DISABLE_OLE1DDE,
            CoCreateInstance, CoInitializeEx, CoTaskMemFree, CoUninitialize,
        },
        UI::Shell::{
            Common::COMDLG_FILTERSPEC, FOS_ALLOWMULTISELECT, FOS_FILEMUSTEXIST,
            FOS_FORCEFILESYSTEM, FOS_PATHMUSTEXIST, FOS_PICKFOLDERS, FileOpenDialog,
            IFileOpenDialog, IShellItem, SHCreateItemFromParsingName, SIGDN_FILESYSPATH,
        },
    },
    core::{HRESULT, HSTRING, PCWSTR},
};

pub type Reply = Result<Option<String>, String>;

/// An empty selection means the user cancelled the dialog.
pub type SelectionReply = Result<Vec<PathBuf>, String>;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Selection {
    Folder,
    Media,
    Zip,
}

pub fn open(
    frame: &eframe::Frame,
    ctx: &egui::Context,
    initial: PathBuf,
    title: &'static str,
) -> Result<mpsc::Receiver<Reply>, String> {
    spawn_dialog(frame, ctx, initial, title, Selection::Folder, |result| {
        // Only directory preferences require a UTF-8 string.
        let Some(path) = result?.pop() else {
            return Ok(None);
        };
        path.into_os_string()
            .into_string()
            .map(Some)
            .map_err(|_| "所选目录的路径无法转换为文本".to_owned())
    })
}

pub fn open_dialog(
    frame: &eframe::Frame,
    ctx: &egui::Context,
    initial: PathBuf,
    title: &'static str,
    selection: Selection,
) -> Result<mpsc::Receiver<SelectionReply>, String> {
    spawn_dialog(frame, ctx, initial, title, selection, |result| result)
}

fn spawn_dialog<T: Send + 'static>(
    frame: &eframe::Frame,
    ctx: &egui::Context,
    initial: PathBuf,
    title: &'static str,
    selection: Selection,
    convert: fn(SelectionReply) -> T,
) -> Result<mpsc::Receiver<T>, String> {
    let Ok(RawWindowHandle::Win32(window)) = frame.window_handle().map(|handle| handle.as_raw())
    else {
        return Err("无法取得控制台窗口".into());
    };
    let owner = window.hwnd;
    let (send, receive) = mpsc::channel();
    let ctx = ctx.clone();
    // The native modal pumps messages on its own STA while the console and its IPC worker keep running.
    thread::Builder::new()
        .name("folder-picker".into())
        .spawn(move || {
            let result = pick(HWND(owner.get() as *mut _), initial, title, selection)
                .map_err(|error| error.to_string());
            let _ = send.send(convert(result));
            ctx.request_repaint();
        })
        .map_err(|error| error.to_string())?;
    Ok(receive)
}

struct Apartment;

impl Drop for Apartment {
    fn drop(&mut self) {
        unsafe { CoUninitialize() };
    }
}

fn pick(
    owner: HWND,
    initial: PathBuf,
    title: &str,
    selection: Selection,
) -> windows::core::Result<Vec<PathBuf>> {
    // The dialog, its shell items, and the result allocation stay on this thread.
    unsafe {
        CoInitializeEx(None, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE).ok()?;
        let _apartment = Apartment;
        let dialog: IFileOpenDialog =
            CoCreateInstance(&FileOpenDialog, None, CLSCTX_INPROC_SERVER)?;
        let mode = match selection {
            Selection::Folder => FOS_PICKFOLDERS,
            Selection::Media | Selection::Zip => {
                let (name, pattern, flags) = match selection {
                    Selection::Zip => (
                        if action75_manager::i18n::english() { windows::core::w!("Wallpaper ZIP") } else { windows::core::w!("互动壁纸 ZIP") },
                        HSTRING::from("*.zip"),
                        FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT,
                    ),
                    _ => (
                        if action75_manager::i18n::english() { windows::core::w!("Videos and images") } else { windows::core::w!("视频或图片") },
                        HSTRING::from(action75_manager::wallpaper_import::media_filter_pattern()),
                        FOS_FILEMUSTEXIST,
                    ),
                };
                dialog.SetFileTypes(&[COMDLG_FILTERSPEC {
                    pszName: name,
                    pszSpec: PCWSTR(pattern.as_ptr()),
                }])?;
                flags
            }
        };
        dialog.SetOptions(dialog.GetOptions()? | mode | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST)?;
        dialog.SetTitle(&HSTRING::from(action75_manager::i18n::tr(title)))?;
        let wide: Vec<u16> = initial.as_os_str().encode_wide().chain(Some(0)).collect();
        if let Ok(folder) =
            SHCreateItemFromParsingName::<_, _, IShellItem>(PCWSTR(wide.as_ptr()), None)
        {
            let _ = dialog.SetFolder(&folder);
        }
        match dialog.Show(owner) {
            Err(error) if error.code() == HRESULT::from_win32(ERROR_CANCELLED.0) => {
                return Ok(Vec::new());
            }
            result => result?,
        }
        if selection != Selection::Zip {
            return Ok(vec![file_path(dialog.GetResult()?)?]);
        }
        let items = dialog.GetResults()?;
        (0..items.GetCount()?)
            .map(|index| file_path(items.GetItemAt(index)?))
            .collect()
    }
}

fn file_path(item: IShellItem) -> windows::core::Result<PathBuf> {
    unsafe {
        let selected = item.GetDisplayName(SIGDN_FILESYSPATH)?;
        let path = OsString::from_wide(selected.as_wide());
        CoTaskMemFree(Some(selected.0.cast()));
        Ok(path.into())
    }
}
