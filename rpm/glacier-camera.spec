Name:       glacier-camera
Summary:    Glacier Camera
Version:    0.2.0
Release:    1
Group:      Qt/Qt
License:    LGPLv2+
URL:        https://github.com/nemomobile-ux/glacier-camera
Source0:    %{name}-%{version}.tar.bz2

Requires:   nemo-qml-plugin-settings
Requires:   qt6-qtmultimedia

BuildRequires:  cmake
BuildRequires:  pkgconfig(Qt6Core)
BuildRequires:  pkgconfig(Qt6Gui)
BuildRequires:  pkgconfig(Qt6Qml)
BuildRequires:  pkgconfig(Qt6Quick)
BuildRequires:  pkgconfig(Qt6Multimedia)
BuildRequires:  pkgconfig(glacierapp)
BuildRequires:  pkgconfig(libcamera)
BuildRequires:  desktop-file-utils
BuildRequires:  qt6-linguist

%description
Camera application for Nemo Mobile, using QtMultimedia with libcamera integration.

%package plugin-hdrplus
Summary:    HDR+ burst processing plugin for Glacier Camera
Group:      Qt/Qt
Requires:   %{name} = %{version}-%{release}

%description plugin-hdrplus
Optional HDR+ burst processing plugin for Glacier Camera.

%prep
%setup -q -n %{name}-%{version}

%build
%cmake \
    -DCMAKE_BUILD_TYPE=Release
%cmake_build

%install
%cmake_install

%files
%defattr(-,root,root,-)
%{_bindir}/%{name}
%{_datadir}/%{name}
%{_datadir}/applications/%{name}.desktop

%files plugin-hdrplus
%defattr(-,root,root,-)
%dir %{_libdir}/glacier-camera
%dir %{_libdir}/glacier-camera/plugins
%{_libdir}/glacier-camera/plugins/libhdrplusplugin.so
