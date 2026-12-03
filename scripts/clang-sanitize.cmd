@echo off
if not defined OUROS_CLANG exit /b 2
"%OUROS_CLANG%" %* -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
exit /b %errorlevel%
