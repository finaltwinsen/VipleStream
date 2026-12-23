// 小型 QR code 編碼器（ISO/IEC 18004）：位元組模式、容錯等級 M、版本 1～40。
// 自己做而不是叫外部服務畫：內容是驗證器的密鑰，不可以離開這個頁面。

// 每個版本：每一塊的容錯碼字數、塊數（等級 M）
const ECC = [10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26,
  26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28]
const BLOCKS = [1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16,
  17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49]

/** 扣掉定位、校正、時序、格式與版本資訊之後放得下幾個碼字 */
function totalCodewords(version) {
  let bits = (16 * version + 128) * version + 64
  if (version >= 2) {
    const n = Math.floor(version / 7) + 2
    bits -= (25 * n - 10) * n - 55
    if (version >= 7) {
      bits -= 36
    }
  }
  return bits >> 3
}

function alignmentPositions(version) {
  if (version === 1) {
    return []
  }
  const n = Math.floor(version / 7) + 2
  const step = version === 32 ? 26 : Math.ceil((version * 4 + 4) / (n * 2 - 2)) * 2
  const out = [6]
  for (let i = n - 2; i >= 0; i--) {
    out.push(version * 4 + 10 - i * step)
  }
  return out
}

// GF(2^8)，多項式 0x11D
const EXP = new Uint8Array(255)
const LOG = new Uint8Array(256)
for (let i = 0, x = 1; i < 255; i++) {
  EXP[i] = x
  LOG[x] = i
  x = (x << 1) ^ (x & 0x80 ? 0x11D : 0)
}
const mul = (a, b) => a && b ? EXP[(LOG[a] + LOG[b]) % 255] : 0

function errorCorrection(data, count) {
  // 生成多項式 (x - 2^0)(x - 2^1)…，不含最高次項
  let gen = [1]
  for (let i = 0; i < count; i++) {
    const next = new Array(gen.length + 1).fill(0)
    gen.forEach((g, j) => {
      next[j] ^= g
      next[j + 1] ^= mul(g, EXP[i])
    })
    gen = next
  }
  const rest = new Array(count).fill(0)
  for (const byte of data) {
    const factor = byte ^ rest.shift()
    rest.push(0)
    for (let i = 0; i < count; i++) {
      rest[i] ^= mul(gen[i + 1], factor)
    }
  }
  return rest
}

function codewords(bytes, version) {
  const ecc = ECC[version - 1]
  const blocks = BLOCKS[version - 1]
  const total = totalCodewords(version)
  const capacity = total - ecc * blocks
  const bits = []
  const push = (value, length) => {
    for (let i = length - 1; i >= 0; i--) {
      bits.push(value >> i & 1)
    }
  }
  push(4, 4)
  push(bytes.length, version < 10 ? 8 : 16)
  bytes.forEach((b) => push(b, 8))
  push(0, Math.min(4, capacity * 8 - bits.length))
  push(0, -bits.length & 7)
  for (let pad = 0xEC; bits.length < capacity * 8; pad ^= 0xEC ^ 0x11) {
    push(pad, 8)
  }
  const data = []
  for (let i = 0; i < bits.length; i += 8) {
    data.push(bits.slice(i, i + 8).reduce((a, b) => a << 1 | b, 0))
  }

  // 分塊；後面幾塊可能多一個資料碼字。輸出時每塊輪流拿一個
  const shortBlocks = blocks - total % blocks
  const shortData = Math.floor(total / blocks) - ecc
  const parts = []
  for (let i = 0, at = 0; i < blocks; i++) {
    const part = data.slice(at, at += shortData + (i < shortBlocks ? 0 : 1))
    parts.push({ part, check: errorCorrection(part, ecc) })
  }
  const out = []
  for (let i = 0; i <= shortData; i++) {
    parts.forEach(({ part }) => i < part.length && out.push(part[i]))
  }
  for (let i = 0; i < ecc; i++) {
    parts.forEach(({ check }) => out.push(check[i]))
  }
  return out
}

const MASKS = [
  (r, c) => (r + c) % 2 === 0,
  (r) => r % 2 === 0,
  (r, c) => c % 3 === 0,
  (r, c) => (r + c) % 3 === 0,
  (r, c) => (Math.floor(r / 2) + Math.floor(c / 3)) % 2 === 0,
  (r, c) => r * c % 2 + r * c % 3 === 0,
  (r, c) => (r * c % 2 + r * c % 3) % 2 === 0,
  (r, c) => ((r + c) % 2 + r * c % 3) % 2 === 0,
]

/** 掃描難易度的扣分（規格的四條規則），越低越好 */
function penalty(m) {
  const n = m.length
  let score = 0
  let dark = 0
  for (const at of [(a, b) => m[a][b], (a, b) => m[b][a]]) {
    for (let a = 0; a < n; a++) {
      let run = 0
      let line = ''
      for (let b = 0; b < n; b++) {
        run = b > 0 && at(a, b) === at(a, b - 1) ? run + 1 : 1
        score += run === 5 ? 3 : run > 5 ? 1 : 0
        line += at(a, b) ? '1' : '0'
      }
      for (let i = 0; i + 11 <= n; i++) {
        const s = line.slice(i, i + 11)
        score += s === '10111010000' || s === '00001011101' ? 40 : 0
      }
    }
  }
  for (let r = 0; r < n; r++) {
    for (let c = 0; c < n; c++) {
      dark += m[r][c] ? 1 : 0
      if (r && c && m[r][c] === m[r - 1][c] && m[r][c] === m[r][c - 1] && m[r][c] === m[r - 1][c - 1]) {
        score += 3
      }
    }
  }
  return score + Math.floor(Math.abs(dark * 20 - n * n * 10) / (n * n)) * 10
}

/**
 * @param {string} text 要編的字串（UTF-8）
 * @returns {boolean[][]} 每一格是不是黑的，不含外圍的留白（畫的時候四邊要各留 4 格）
 */
export function qrMatrix(text) {
  const bytes = [...new TextEncoder().encode(text)]
  let version = 1
  while (version <= 40 && (totalCodewords(version) - ECC[version - 1] * BLOCKS[version - 1]) * 8 < 4 + (version < 10 ? 8 : 16) + bytes.length * 8) {
    version++
  }
  if (version > 40) {
    throw new Error('text too long for a QR code')
  }

  const n = version * 4 + 17
  const m = Array.from({ length: n }, () => new Array(n).fill(false))
  const fixed = Array.from({ length: n }, () => new Array(n).fill(false))  // 不放資料、不套遮罩的格子
  const set = (r, c, dark) => {
    m[r][c] = dark
    fixed[r][c] = true
  }

  for (let i = 0; i < n; i++) {
    set(6, i, i % 2 === 0)
    set(i, 6, i % 2 === 0)
  }
  for (const [r, c] of [[3, 3], [3, n - 4], [n - 4, 3]]) {
    for (let dr = -4; dr <= 4; dr++) {
      for (let dc = -4; dc <= 4; dc++) {
        const ring = Math.max(Math.abs(dr), Math.abs(dc))
        if (r + dr >= 0 && r + dr < n && c + dc >= 0 && c + dc < n) {
          set(r + dr, c + dc, ring !== 2 && ring !== 4)
        }
      }
    }
  }
  const align = alignmentPositions(version)
  const last = align.length - 1
  align.forEach((r, i) => align.forEach((c, j) => {
    if ((i === 0 && j === 0) || (i === 0 && j === last) || (i === last && j === 0)) {
      return  // 跟定位圖案重疊
    }
    for (let dr = -2; dr <= 2; dr++) {
      for (let dc = -2; dc <= 2; dc++) {
        set(r + dr, c + dc, Math.max(Math.abs(dr), Math.abs(dc)) !== 1)
      }
    }
  }))
  if (version >= 7) {
    let rest = version
    for (let i = 0; i < 12; i++) {
      rest = rest << 1 ^ (rest >> 11) * 0x1F25
    }
    const info = version << 12 | rest
    for (let i = 0; i < 18; i++) {
      const a = n - 11 + i % 3
      const b = Math.floor(i / 3)
      set(a, b, (info >> i & 1) === 1)
      set(b, a, (info >> i & 1) === 1)
    }
  }
  const format = (mask) => {
    let rest = mask  // 等級 M 的代號是 00
    for (let i = 0; i < 10; i++) {
      rest = rest << 1 ^ (rest >> 9) * 0x537
    }
    const info = (mask << 10 | rest) ^ 0x5412
    for (let i = 0; i < 15; i++) {
      const dark = (info >> i & 1) === 1
      set(i < 6 ? i : i < 8 ? i + 1 : n - 15 + i, 8, dark)
      set(8, i < 8 ? n - 1 - i : i === 8 ? 7 : 14 - i, dark)
    }
    set(n - 8, 8, true)
  }
  format(0)  // 先佔住位置

  const data = codewords(bytes, version)
  let bit = 0
  for (let right = n - 1; right > 0; right -= 2) {
    if (right === 6) {
      right = 5  // 時序那一欄整欄跳過
    }
    const up = (right + 1 & 2) === 0
    for (let i = 0; i < n; i++) {
      const r = up ? n - 1 - i : i
      for (const c of [right, right - 1]) {
        if (!fixed[r][c]) {
          m[r][c] = (data[bit >> 3] >> (7 - (bit & 7)) & 1) === 1  // 碼字用完後剩下的格子留白
          bit++
        }
      }
    }
  }

  const apply = (mask) => {
    for (let r = 0; r < n; r++) {
      for (let c = 0; c < n; c++) {
        if (!fixed[r][c] && MASKS[mask](r, c)) {
          m[r][c] = !m[r][c]
        }
      }
    }
  }
  let best = 0
  let lowest = Infinity
  for (let mask = 0; mask < 8; mask++) {
    apply(mask)
    format(mask)
    const score = penalty(m)
    if (score < lowest) {
      lowest = score
      best = mask
    }
    apply(mask)  // 再套一次就還原
  }
  apply(best)
  format(best)
  return m
}
