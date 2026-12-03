#!/usr/bin/env bash
# VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：自動判斷 VR 格式的測試片段（全部用 FFmpeg 合成，沒有任何下載的影片）。
#
# 全景來源三組：
#   S：用 geq 直接在球面上畫的圖樣（3D 座標的正弦波相乘＋符號格紋），左右邊界與兩極都是連續的（像真的 360° 影片）；
#   A、B：六個測試圖樣（testsrc2、mandelbrot、perlin、life、cellauto…）拼成立方體貼圖（3×2）再用 v360 轉成經緯圖
#        （立方體的邊有接縫，背面中央那條也接不起來，所以只拿來做 180°、魚眼與平面）。
# 從全景投影出各種格式（右眼＝全景轉一個小角度，模擬視差）：
#   360 單眼／上下／左右、180°（半經緯）單眼／左右／上下、等距魚眼 180°／200° 單眼／左右（geq 自己算，圓外是黑的；
#   v360 的 fisheye 輸出不是內切圓）、平面（直線投影）單眼、平面 3D 半寬左右／全寬左右／半高上下、一般的 16:9 測試圖樣、
#   2.39:1 加黑邊、4:3、1:1。
# 中繼資料版本：mp4 的 Google Spherical V1（XMP）／V2（st3d＋sv3d，inject_sv.py）、mkv 的 StereoMode、H.264 frame packing SEI。
#
# 用法：bash gen_corpus.sh <輸出目錄> [holdout]（約 2 分鐘、120 MB）。輸出 manifest.tsv：檔名<TAB>正確格式<TAB>中繼資料種類
# 會用亂數的來源（perlin、life、cellauto、sierpinski、gradients）都固定種子（gradients 的顏色與方向預設是另一個不吃 seed 的亂數，所以明寫），同一台機器、同一版 FFmpeg 重產的語料一致，判斷結果可重現。
# holdout＝另一組沒有拿來調參數的片段：換圖樣、換視差（1°／4°）、換解析度，檢查判斷規則是不是只對調參數的那一組有效
set -euo pipefail
OUT=${1:?output dir}
SET=${2:-main}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
cd "$OUT"
FF="ffmpeg -hide_banner -loglevel error -y"
DUR=3
ENC="-c:v libx264 -preset veryfast -crf 26 -g 5 -pix_fmt yuv420p -an"

mkpano() {  # $1 名稱 $2..$7 六個來源（立方體貼圖）
  local n=$1; shift
  local i=0 inputs=() labels=""
  for s in "$@"; do
    inputs+=(-f lavfi -t $DUR -i "$s")
    labels+="[$i:v]scale=512:512,setsar=1,format=yuv420p[f$i];"
    i=$((i+1))
  done
  $FF "${inputs[@]}" -filter_complex "${labels}[f0][f1][f2]hstack=3[t];[f3][f4][f5]hstack=3[b];[t][b]vstack,v360=c3x2:e:w=2048:h=1024[o]" \
      -map "[o]" -r 10 $ENC "pano_$n.mp4"
}
if [ "$SET" = holdout ]; then
mkpano A "rgbtestsrc=s=512x512:r=10" "perlin=s=512x512:r=10:octaves=2:persistence=0.7:random_mode=seed:random_seed=101" "gradients=s=512x512:r=10:n=5:c0=red:c1=yellow:c2=green:c3=blue:c4=white:x0=0:y0=0:x1=511:y1=511:seed=102" \
         "mandelbrot=s=512x512:r=10:start_scale=1.5:inner=period" "life=s=512x512:r=10:ratio=0.5:mold=30:seed=103" "pal100bars=s=512x512:r=10"
mkpano B "zoneplate=s=512x512:r=10:kx2=40:ky2=40" "yuvtestsrc=s=512x512:r=10" "perlin=s=512x512:r=10:octaves=7:persistence=0.4:random_mode=seed:random_seed=104" \
         "cellauto=s=512x512:r=10:rule=30:seed=105" "testsrc2=s=512x512:r=10" "allyuv"
YAW_A=1.0; YAW_B=4.0
else
mkpano A "testsrc2=s=512x512:r=10" "mandelbrot=s=512x512:r=10" "perlin=s=512x512:r=10:random_mode=seed:random_seed=106" "life=s=512x512:r=10:mold=10:ratio=0.3:seed=107" \
         "cellauto=s=512x512:r=10:rule=110:seed=108" "sierpinski=s=512x512:r=10:seed=109"
mkpano B "perlin=s=512x512:r=10:octaves=5:random_mode=seed:random_seed=110" "smptehdbars=s=512x512:r=10" "zoneplate=s=512x512:r=10" "testsrc=s=512x512:r=10" \
         "mandelbrot=s=512x512:r=10:start_scale=0.5" "colorspectrum=s=512x512:r=10"
YAW_A=2.5; YAW_B=2.5
fi
# S：球面上的連續圖樣。方向 d＝(cos lat sin lon, sin lat, cos lat cos lon)
LAT="(0.5-Y/H)*PI"; LON="(X/W-0.5)*2*PI"
DX="cos($LAT)*sin($LON)"; DY="sin($LAT)"; DZ="cos($LAT)*cos($LON)"
SEXPR="128+45*sin(13*$DX+9*$DY+T)*cos(17*$DY-11*$DZ)+30*(2*gt(sin(21*$DX+0.7)*sin(21*$DY+0.4)*sin(21*$DZ+1.1),0)-1)+20*sin(37*$DZ+29*$DX-2*T)"
[ "$SET" = holdout ] && SEXPR="120+60*sin(7*$DX-5*$DZ+2*T)*sin(9*$DY+3*$DX)+35*(2*gt(sin(31*$DY+0.3)*sin(27*$DZ+0.9)*sin(29*$DX+0.2),0)-1)"
$FF -f lavfi -i "nullsrc=s=2048x1024:r=10:d=$DUR,format=gray" -vf "geq=lum='$SEXPR'" $ENC pano_S.mp4

: > manifest.tsv
emit() { printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> manifest.tsv; }

# 等距魚眼（geq）：輸出放在全景的左上角 HxH 再裁出來。$1＝視角（度）、$2＝邊長
fisheye() {
  local fov=$1 n=$2
  local F; F=$(awk -v d="$fov" 'BEGIN{printf "%.5f", d*3.14159265/180}')
  echo "scale=$((n*2)):$n,format=gray,geq=lum='st(0,2*X/H-1);st(1,1-2*Y/H);st(2,hypot(ld(0),ld(1))+1e-6);st(3,ld(2)*$F/2);if(gt(ld(2),1),0,p((atan2(sin(ld(3))*ld(0)/ld(2),cos(ld(3)))/(2*PI)+0.5)*W,(0.5-asin(sin(ld(3))*ld(1)/ld(2))/PI)*H))',crop=$n:$n:0:0"
}

# $1 全景、$2 一眼的濾鏡、$3 右眼轉幾度、$4 檔名、$5 排法（mono／sbs／tb／hsbs／htb）、$6 正確格式
mk() {
  local pano=$1 eye=$2 yaw=$3 name=$4 lay=$5 truth=$6
  local R="v360=e:e:yaw=$yaw,$eye"
  local fc
  case $lay in
    mono) fc="[0:v]$eye[o]" ;;
    sbs)  fc="[0:v]split[a][b];[a]$eye[l];[b]$R[r];[l][r]hstack[o]" ;;
    tb)   fc="[0:v]split[a][b];[a]$eye[l];[b]$R[r];[l][r]vstack[o]" ;;
    hsbs) fc="[0:v]split[a][b];[a]$eye,scale=iw/2:ih[l];[b]$R,scale=iw/2:ih[r];[l][r]hstack[o]" ;;
    htb)  fc="[0:v]split[a][b];[a]$eye,scale=iw:ih/2[l];[b]$R,scale=iw:ih/2[r];[l][r]vstack[o]" ;;
  esac
  $FF -i "pano_$pano.mp4" -filter_complex "$fc" -map "[o]" $ENC "$name"
  emit "$name" "$truth" "none"
}

FLAT="v360=e:flat:h_fov=90:v_fov=58.7:w=1920:h=1080"
H180="v360=e:hequirect:w=1024:h=1024"
E360="v360=e:e:w=1536:h=768"
# 360：只用連續的 S（立方體拼的有接縫，不像真的 360° 片）
mk S "v360=e:e:w=2048:h=1024" 2.5 c360mono_S.mp4 mono 360-mono
mk S "$E360" 2.5 c360tb_S.mp4  tb  360-tb
mk S "$E360" 2.5 c360sbs_S.mp4 sbs 360-sbs
mk S "$H180" 2.5 c180sbs_S.mp4 sbs 180-sbs
mk S "$(fisheye 180 1024)" 2.5 cfishsbs_S.mp4 sbs fisheye-sbs
for P in A B; do
  Y=$YAW_A; [ $P = B ] && Y=$YAW_B
  mk $P "$H180" $Y "c180mono_$P.mp4" mono 180-mono
  mk $P "$H180" $Y "c180sbs_$P.mp4"  sbs  180-sbs
  mk $P "$H180" $Y "c180tb_$P.mp4"   tb   180-tb
  mk $P "$(fisheye 180 1024)" $Y "cfishsbs_$P.mp4"    sbs  fisheye-sbs
  mk $P "$(fisheye 180 1024)" $Y "cfishmono_$P.mp4"   mono fisheye-mono
  mk $P "$(fisheye 200 1024)" $Y "cfish200sbs_$P.mp4" sbs  fisheye200-sbs
  mk $P "$FLAT" $(awk -v y=$Y "BEGIN{print y/2}") "cflat_$P.mp4"     mono flat
  mk $P "$FLAT" $(awk -v y=$Y "BEGIN{print y/2}") "cflathsbs_$P.mp4" hsbs flat-sbs
  mk $P "$FLAT" $(awk -v y=$Y "BEGIN{print y/2}") "cflatfsbs_$P.mp4" sbs  flat-sbs
  mk $P "$FLAT" $(awk -v y=$Y "BEGIN{print y/2}") "cflathtb_$P.mp4"  htb  flat-tb
done
# 一般的平面片：16:9 測試圖樣、2.39:1 加黑邊、4:3、1:1
$FF -f lavfi -t $DUR -i "testsrc2=s=1920x1080:r=10" $ENC cplain_169.mp4; emit cplain_169.mp4 flat none
$FF -f lavfi -t $DUR -i "mandelbrot=s=1920x804:r=10" -vf "pad=1920:1080:0:138:black" $ENC cplain_239lb.mp4; emit cplain_239lb.mp4 flat none
$FF -f lavfi -t $DUR -i "perlin=s=1440x1080:r=10:octaves=4:random_mode=seed:random_seed=111" $ENC cplain_43.mp4; emit cplain_43.mp4 flat none
$FF -f lavfi -t $DUR -i "life=s=1080x1080:r=10:mold=10:ratio=0.2:seed=112" $ENC cplain_square.mp4; emit cplain_square.mp4 flat none
$FF -f lavfi -t $DUR -i "smptehdbars=s=1920x1080:r=10" $ENC cplain_bars.mp4; emit cplain_bars.mp4 flat none

# ── 中繼資料版本 ──
# mkv StereoMode（matroska 的 stereo_mode 標籤）
$FF -i cflathsbs_A.mp4 -c copy -fflags +bitexact -metadata:s:v:0 stereo_mode=left_right mflathsbs_A.mkv; emit mflathsbs_A.mkv flat-sbs mkv-stereo
$FF -i c360tb_S.mp4 -c copy -fflags +bitexact -metadata:s:v:0 stereo_mode=top_bottom m360tb_S.mkv; emit m360tb_S.mkv 360-tb mkv-stereo
# H.264 frame packing SEI（3＝左右、4＝上下）
$FF -i cflathsbs_B.mp4 -c:v libx264 -preset veryfast -crf 26 -g 5 -pix_fmt yuv420p -x264-params frame-packing=3 -an sflathsbs_B.mp4
emit sflathsbs_B.mp4 flat-sbs sei
$FF -i cflathtb_B.mp4 -c:v libx264 -preset veryfast -crf 26 -g 5 -pix_fmt yuv420p -x264-params frame-packing=4 -an sflathtb_B.mp4
emit sflathtb_B.mp4 flat-tb sei
# Google Spherical V2（st3d＋sv3d）與 V1（XMP）
python "$HERE/inject_sv.py" v2 c360mono_S.mp4 v2360mono_S.mp4 mono 360;   emit v2360mono_S.mp4 360-mono sv-v2
python "$HERE/inject_sv.py" v2 c180sbs_B.mp4 v2180sbs_B.mp4 left-right 180; emit v2180sbs_B.mp4 180-sbs sv-v2
python "$HERE/inject_sv.py" v2 c360tb_S.mp4 v2360tb_S.mp4 top-bottom 360;  emit v2360tb_S.mp4 360-tb sv-v2
python "$HERE/inject_sv.py" v1 c360mono_S.mp4 v1360mono_S.mp4 mono 360;   emit v1360mono_S.mp4 360-mono sv-v1
python "$HERE/inject_sv.py" v1 c360sbs_S.mp4 v1360sbs_S.mp4 left-right 360;  emit v1360sbs_S.mp4 360-sbs sv-v1
rm -f pano_A.mp4 pano_B.mp4 pano_S.mp4
echo "corpus: $(wc -l < manifest.tsv) clips in $OUT"
