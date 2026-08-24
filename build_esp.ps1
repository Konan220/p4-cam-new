# ESP-P4-CAT 编译脚本 (命令行编译, 避免 IDE/终端解析问题)
$env:IDF_PATH = "O:\Env\ESPIDF\v6.0.2\v6.0.2\esp-idf"
$env:IDF_TOOLS_PATH = "C:\Espressif"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\tools\python\v6.0.2\venv"
$env:IDF_PYTHON_CHECK_CONSTRAINTS = "no"
$env:ESP_IDF_VERSION = "6.0"
$env:PATH = "C:\Espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin;C:\Espressif\tools\cmake\3.30.2\bin;C:\Espressif\tools\ninja\1.12.1;C:\Espressif\tools\python\v6.0.2\venv\Scripts;$env:PATH"
Set-Location "O:\Soft\ESPIDF_Project\ESP_P4_CAT"
& "C:\Espressif\tools\python\v6.0.2\venv\Scripts\python.exe" "O:\Env\ESPIDF\v6.0.2\v6.0.2\esp-idf\tools\idf.py" build
