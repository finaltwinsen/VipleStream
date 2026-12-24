// 瀏覽器的 API 有時候不成功也不失敗，永遠沒有結果。開場的每一步都要有期限，不然使用者只看到一直轉圈。

/** 期限內沒有結果就當作失敗 */
export function within(promise, ms) {
  let timer = 0;
  const late = new Promise((_, fail) => {
    timer = setTimeout(() => fail(new Error('timeout')), ms);
  });
  return Promise.race([promise, late]).finally(() => clearTimeout(timer));
}
