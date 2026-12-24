// 沒有 WebCodecs 的瀏覽器改用相容版頁面。這個檔與 compat.* 要用 2017 年的瀏覽器看得懂的語法（見 compat.js）。
if (typeof VideoDecoder === 'undefined') location.replace('compat.html');
