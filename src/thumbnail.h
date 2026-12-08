#pragma once

// GNOME のサムネイル作成ツールとして動く: iv --thumbnail <大きさ> <入力> <出力 PNG>
// 画像を長辺が <大きさ> 以下になるよう縮小して PNG で書き出す。成功すれば 0 を返す
int runThumbnailer(int argc, char** argv);
