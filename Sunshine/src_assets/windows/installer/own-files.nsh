; §REVIEW-1223 R9-M2：解除安裝只刪自己裝的檔案。server 與 client 的安裝程式共用。
;
; 清單是 $INSTDIR\viple_files.txt：UTF-16LE、沒有 BOM，一行一個相對路徑。
;   - 建置時由 ${STAGE} 產生，包進安裝程式與解除安裝程式各一份。File /r 也會建立空資料夾，所以完全空的資料夾
;     也列進去，寫成「<資料夾>\_」：沒有這個檔案，刪檔那一輪不會刪到東西，刪空資料夾那一輪才認得它。
;   - 安裝與升級時跟原有的清單取聯集：舊版才有、新版沒有的檔案，解除安裝時也要認得。
;   - 自動更新（server 的更新腳本、client 的 updateapply_win.h）換檔前把新版的檔案補進同一份清單。
; 解除安裝照這兩份清單逐檔刪，再由下往上刪「空的」資料夾。清單以外的檔案一律留著，資料夾也就留著。
; 清單在安裝目錄裡，內容不當成可信：含「..」「:」萬用字元、或以分隔字元開頭的行都跳過。
;
; 路徑傳給 PowerShell 一律走環境變數 VIPLE_INSTDIR（§REVIEW-1223 R9-L9）：直接接進單引號字串時，路徑含單引號
; 會讓整段指令解析失敗；-like 的樣式也會被路徑裡的中括號影響。

!define VIPLE_LIST_NAME "viple_files.txt"
!tempfile VIPLE_LIST
!system `powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $r=(Get-Item -LiteralPath '${STAGE}').FullName.TrimEnd('\'); $f=@(Get-ChildItem -LiteralPath $r -Recurse -File -Force | ForEach-Object { $_.FullName.Substring($r.Length+1) }); if ($f.Count -eq 0) { exit 1 }; $f+=@(Get-ChildItem -LiteralPath $r -Recurse -Directory -Force | Where-Object { @(Get-ChildItem -LiteralPath $_.FullName -Force).Count -eq 0 } | ForEach-Object { $_.FullName.Substring($r.Length+1)+'\_' }); [IO.File]::WriteAllLines('${VIPLE_LIST}', $f, (New-Object Text.UnicodeEncoding($false,$false)))"` = 0

; PowerShell 條件：這個行程的執行檔在安裝目錄裡
!define PS_IN_INSTDIR "$$_.Path -and $$_.Path.StartsWith($$env:VIPLE_INSTDIR + '\', 'OrdinalIgnoreCase')"

; 呼叫任何用到 VIPLE_INSTDIR 的 PowerShell 之前先執行。$INSTDIR 改了就要再執行一次。
!macro VIPLE_SET_INSTDIR_ENV
  System::Call 'kernel32::SetEnvironmentVariableW(w "VIPLE_INSTDIR", w "$INSTDIR")'
!macroend

; 安裝：把這一版的清單併進安裝目錄的清單。併不了（PowerShell 不能用）就直接放這一版的。
; 用到呼叫端定義的 PS_STACK。
!macro VIPLE_LIST_INSTALL
  InitPluginsDir
  File "/oname=$PLUGINSDIR\${VIPLE_LIST_NAME}" "${VIPLE_LIST}"
  System::Call 'kernel32::SetEnvironmentVariableW(w "VIPLE_NEWLIST", w "$PLUGINSDIR\${VIPLE_LIST_NAME}")'
  !insertmacro PS_STACK "$$ErrorActionPreference='Stop'; $$e = New-Object Text.UnicodeEncoding($$false,$$false); $$p = Join-Path $$env:VIPLE_INSTDIR '${VIPLE_LIST_NAME}'; $$o = @(); if (Test-Path -LiteralPath $$p) { $$o = @([IO.File]::ReadAllLines($$p, $$e)) }; $$n = @([IO.File]::ReadAllLines($$env:VIPLE_NEWLIST, $$e)); [IO.File]::WriteAllLines($$p, [string[]]@(@($$n + $$o) | Where-Object { $$_ } | Sort-Object -Unique), $$e); 'ok'"
  ${If} $0 != "ok$\r$\n"
  ${AndIf} $0 != "ok"
    CopyFiles /SILENT "$PLUGINSDIR\${VIPLE_LIST_NAME}" "$INSTDIR\${VIPLE_LIST_NAME}"
  ${EndIf}
!macroend

; 一份清單處理一輪。$R0＝清單檔、$R9＝"files"（刪檔）或 "dirs"（刪空資料夾）。用掉 $R1～$R6。
Function un.VipleListPass
  ClearErrors
  FileOpen $R1 $R0 r
  ${If} ${Errors}
    Return
  ${EndIf}
  ${Do}
    ClearErrors
    FileReadUTF16LE $R1 $R2
    ${If} ${Errors}
      ${ExitDo}
    ${EndIf}
    ; 去掉行尾，並檢查每個字元
    StrCpy $R3 0
    StrCpy $R6 "ok"
    ${Do}
      StrCpy $R4 $R2 1 $R3
      ${If} $R4 == ""
      ${OrIf} $R4 == "$\r"
      ${OrIf} $R4 == "$\n"
        StrCpy $R2 $R2 $R3
        ${ExitDo}
      ${EndIf}
      ${If} $R4 == ":"
      ${OrIf} $R4 == "*"
      ${OrIf} $R4 == "?"
      ${OrIf} $R4 == "/"
        StrCpy $R6 "bad"
      ${EndIf}
      StrCpy $R5 $R2 2 $R3
      ${If} $R5 == ".."
        StrCpy $R6 "bad"
      ${EndIf}
      IntOp $R3 $R3 + 1
    ${Loop}
    StrCpy $R4 $R2 1
    ${If} $R2 == ""
    ${OrIf} $R4 == "\"
    ${OrIf} $R6 != "ok"
      ${Continue}
    ${EndIf}
    ${If} $R9 == "files"
      Delete "$INSTDIR\$R2"
      Delete "$INSTDIR\$R2.old"
    ${Else}
      ; 由下往上：RMDir 不加 /r，裡面還有東西就刪不掉、留著
      ${Do}
        ${GetParent} "$R2" $R2
        ${If} $R2 == ""
          ${ExitDo}
        ${EndIf}
        RMDir "$INSTDIR\$R2"
        ; 更新換檔時的備份（<資料夾>.old），正常情況更新完就刪了
        RMDir /r "$INSTDIR\$R2.old"
      ${Loop}
    ${EndIf}
  ${Loop}
  FileClose $R1
FunctionEnd

; 解除安裝：照兩份清單刪檔，再刪空資料夾，最後刪清單自己。
!macro VIPLE_LIST_UNINSTALL
  InitPluginsDir
  File "/oname=$PLUGINSDIR\${VIPLE_LIST_NAME}" "${VIPLE_LIST}"
  StrCpy $R9 "files"
  StrCpy $R0 "$PLUGINSDIR\${VIPLE_LIST_NAME}"
  Call un.VipleListPass
  StrCpy $R0 "$INSTDIR\${VIPLE_LIST_NAME}"
  Call un.VipleListPass
  StrCpy $R9 "dirs"
  StrCpy $R0 "$PLUGINSDIR\${VIPLE_LIST_NAME}"
  Call un.VipleListPass
  StrCpy $R0 "$INSTDIR\${VIPLE_LIST_NAME}"
  Call un.VipleListPass
  Delete "$INSTDIR\${VIPLE_LIST_NAME}"
  Delete "$INSTDIR\${VIPLE_LIST_NAME}.new"
!macroend
