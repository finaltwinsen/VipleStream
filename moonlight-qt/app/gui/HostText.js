.pragma library

// §REVIEW-1224 S3-6／S3-7：主機、遊戲與帳號的名稱一律照字面顯示。
// Text／Label 直接設 textFormat: Text.PlainText。Button、MenuItem、ItemDelegate、CheckBox、ComboBox 的選項，
// 以及 TextField 的 placeholderText 沒有這個設定（格式自動判斷），放進去之前先經過 plain()。
// 做法是在會被當成標記的字元後面加一個看不見的零寬空格，畫面上看起來一樣。
// 只拿來顯示：要送回主機、拿來比對或存檔的值不可以經過這裡。
function plain(text) {
    if (text === undefined || text === null) {
        return ""
    }
    return String(text).replace(/</g, "<\u200b").replace(/&(?=lt;)/g, "&\u200b")
}
