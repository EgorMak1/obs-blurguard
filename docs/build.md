# Сборка BlurGuard для Windows x64

Нужны Visual Studio Build Tools с MSVC x64, Windows SDK, PowerShell 7 и CMake 3.28+. Для генератора Visual Studio 2026 нужен CMake 4.2+. Инструменты сборки работают с исходниками и переносимым пакетом OBS 33.0.3, ONNX Runtime DirectML 1.24.4 и DirectML 1.15.4.

```powershell
& ./tools/fetch-dependencies.ps1
& ./tools/build.ps1 -Mode Production
& ./tools/build-installer.ps1
& ./tools/write-checksums.ps1
```

Для пиксельных тестов вызовите `& ./tools/build.ps1 -Mode Test` на компьютере с D3D11. Рабочий ZIP не содержит диагностический модуль. Хост GitHub Actions выполняет тест временной шкалы при сборке рабочего ZIP. Аппаратные тесты проходят отдельно.

Пакеты находятся в `dist`. Данные моделей устанавливаются отдельно. Имя модуля `obs-censor` сохранено для обновления поверх прежней установки.
