APP := szpontedit
EXTRA_OBJECTS := szpontedit_document.o
APP_LIBS := -lX11
include ../application.mk

# Prefer local sources during the directory migration.
vpath szpontedit.cpp ../szpontapps
CXXFLAGS_APPS += -iquote . -iquote ../szpontapps
