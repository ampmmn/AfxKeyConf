# あふｗ キー設定ツール

`afxkconf.exe`を起動すると、WebView2を埋め込んだ設定画面とループバック接続専用の一時Webサーバーを起動します。画面を閉じるとサーバーも終了します。設定ファイルは実行ファイルと同じフォルダーの`AFXW.KEY`です。

Windows 11に通常含まれるMicrosoft Edge WebView2 Runtimeが必要です。Runtimeが見つからない場合はダウンロードページを開く案内が表示されます。Runtimeはアプリには同梱しません。

## ビルド

Visual Studio 2022と「C++によるデスクトップ開発」ワークロードを使用します。初回ビルド時はNuGetからWebView2 SDKを復元します。Developer PowerShell for VS 2022でリポジトリのルートから次を実行してください。

```powershell
MSBuild.exe .\afxwkeyconfigsvr.vcxproj /restore /m /p:Configuration=Release /p:Platform=x64
```

生成先は`bin\x64\Release\afxkconf.exe`です。`web\index.html`と`specification.md`はリソースとして実行ファイルに含まれます。

## 使い方

1. `afxkconf.exe`を`afxw.exe`と同じフォルダーに置き、起動します。
2. 画面ごとに割り当てを追加、編集、削除します。キー入力取得とキー・修飾キーの選択の両方を利用できます。
3. 「保存」を押すと`AFXW.KEY`が更新されます。変更はあふｗの再起動後に反映されます。
4. 「全設定を初期状態にする」を選び、「保存」を押すと`AFXW.KEY`自体を削除します。

キー入力取得ではブラウザーが処理するショートカットなどを捕捉できない場合があります。その場合は選択方式を使用してください。保存時はツールが認識する設定からファイルを再生成するため、手作業で追加されたコメントや未知の設定行は保持されません。保存前にファイルが外部で変更されていた場合は、上書きを避けるため保存を拒否します。
