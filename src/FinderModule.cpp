#include <pcl/Bitmap.h>
#include <pcl/CheckBox.h>
#include <pcl/Dialog.h>
#include <pcl/Edit.h>
#include <pcl/Console.h>
#include <pcl/ErrorHandler.h>
#include <pcl/File.h>
#include <pcl/GlobalSettings.h>
#include <pcl/KeyCodes.h>
#include <pcl/MessageBox.h>
#include <pcl/MetaModule.h>
#include <pcl/MetaProcess.h>
#include <pcl/Process.h>
#include <pcl/ProcessImplementation.h>
#include <pcl/ProcessInterface.h>
#include <pcl/PushButton.h>
#include <pcl/Settings.h>
#include <pcl/Sizer.h>
#include <pcl/Timer.h>
#include <pcl/TreeBox.h>
#include <pcl/Version.h>

#if defined( __PCL_MACOSX )
#  include <CoreGraphics/CoreGraphics.h>
#  include <objc/message.h>
#  include <objc/runtime.h>
#elif defined( __PCL_WINDOWS )
#  define NOMINMAX
#  include <windows.h>
#else
#  include <X11/Xlib.h>
#  include <dlfcn.h>
#  include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <memory>
#include <vector>

#define MODULE_VERSION_MAJOR     1
#define MODULE_VERSION_MINOR     0
#define MODULE_VERSION_REVISION  5
#define MODULE_VERSION_BUILD     0
#define MODULE_VERSION_LANGUAGE  eng

using namespace pcl;

namespace
{

#if defined( __PCL_MACOSX )
// Cocoa calls through the Objective-C runtime, since the AppKit headers cannot
// be included in C++.
template <typename R, typename... Args>
R CocoaSend( id object, const char* selector, Args... args )
{
   return reinterpret_cast<R (*)( id, SEL, Args... )>( objc_msgSend )( object, sel_registerName( selector ), args... );
}

CGRect CocoaRect( id object, const char* selector )
{
#  if defined( __x86_64__ )
   return reinterpret_cast<CGRect (*)( id, SEL )>( objc_msgSend_stret )( object, sel_registerName( selector ) );
#  else
   return CocoaSend<CGRect>( object, selector );
#  endif
}
#endif

// A display in global coordinates. The work area excludes the menu bar, the
// Dock, the taskbar and panels.
struct DisplayArea
{
   pcl::Rect bounds;
   pcl::Rect workArea;
};

// The active displays, the primary one first. Empty if they are unknown.
std::vector<DisplayArea> ActiveDisplays()
{
   std::vector<DisplayArea> displays;

#if defined( __PCL_MACOSX )
   // The first screen is the primary one. Cocoa has its origin at the lower
   // left corner of that screen, with y pointing upwards.
   id screens = CocoaSend<id>( reinterpret_cast<id>( objc_getClass( "NSScreen" ) ), "screens" );
   unsigned long count = CocoaSend<unsigned long>( screens, "count" );
   double primaryHeight = 0;
   for ( unsigned long i = 0; i < count; ++i )
   {
      id screen = CocoaSend<id>( screens, "objectAtIndex:", i );
      CGRect frame = CocoaRect( screen, "frame" );
      if ( i == 0 )
         primaryHeight = frame.size.height;
      auto toGlobal = [primaryHeight]( const CGRect& r )
      {
         return pcl::Rect( int( r.origin.x ), int( primaryHeight - r.origin.y - r.size.height ),
                           int( r.origin.x + r.size.width ), int( primaryHeight - r.origin.y ) );
      };
      displays.push_back( { toGlobal( frame ), toGlobal( CocoaRect( screen, "visibleFrame" ) ) } );
   }
#elif defined( __PCL_WINDOWS )
   EnumDisplayMonitors( nullptr, nullptr,
      []( HMONITOR monitor, HDC, LPRECT, LPARAM data ) -> BOOL
      {
         auto& displays = *reinterpret_cast<std::vector<DisplayArea>*>( data );
         MONITORINFO info = { sizeof( MONITORINFO ) };
         if ( GetMonitorInfo( monitor, &info ) )
         {
            auto toRect = []( const RECT& r ) { return pcl::Rect( r.left, r.top, r.right, r.bottom ); };
            bool primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            displays.insert( primary ? displays.begin() : displays.end(),
                             DisplayArea{ toRect( info.rcMonitor ), toRect( info.rcWork ) } );
         }
         return TRUE;
      }, reinterpret_cast<LPARAM>( &displays ) );
#else
   Display* display = XOpenDisplay( nullptr );
   if ( display == nullptr )
      return displays;

   int screen = DefaultScreen( display );

   // The X screen spans all monitors. Xinerama knows the single ones; it is
   // loaded at run time to avoid a further dependency.
   struct XineramaScreen
   {
      int number;
      short x, y, width, height;
   };
   static void* xinerama = dlopen( "libXinerama.so.1", RTLD_LAZY );
   if ( xinerama != nullptr )
   {
      auto queryScreens = reinterpret_cast<XineramaScreen* (*)( Display*, int* )>( dlsym( xinerama, "XineramaQueryScreens" ) );
      int count = 0;
      XineramaScreen* screens = (queryScreens != nullptr) ? queryScreens( display, &count ) : nullptr;
      if ( screens != nullptr )
      {
         for ( int i = 0; i < count; ++i )
         {
            int x = screens[i].x, y = screens[i].y;
            pcl::Rect r( x, y, x + screens[i].width, y + screens[i].height );
            displays.push_back( { r, r } );
         }
         XFree( screens );
      }
   }
   if ( displays.empty() )
   {
      pcl::Rect r( 0, 0, XDisplayWidth( display, screen ), XDisplayHeight( display, screen ) );
      displays.push_back( { r, r } );
   }

   // x, y, width and height of the work area of the first virtual desktop.
   Atom type;
   int format = 0;
   unsigned long count = 0, remaining = 0;
   unsigned char* data = nullptr;
   if ( XGetWindowProperty( display, RootWindow( display, screen ), XInternAtom( display, "_NET_WORKAREA", False ),
                            0, 4, False, AnyPropertyType, &type, &format, &count, &remaining, &data ) == Success
     && data != nullptr )
   {
      if ( format == 32 && count == 4 )
      {
         const long* area = reinterpret_cast<const long*>( data );
         for ( DisplayArea& d : displays )
         {
            pcl::Rect r( Max( d.bounds.x0, int( area[0] ) ), Max( d.bounds.y0, int( area[1] ) ),
                         Min( d.bounds.x1, int( area[0] + area[2] ) ), Min( d.bounds.y1, int( area[1] + area[3] ) ) );
            if ( r.x0 < r.x1 && r.y0 < r.y1 )
               d.workArea = r;
         }
      }
      XFree( data );
   }
   XCloseDisplay( display );
#endif

   return displays;
}

// The right edge, in global coordinates, of the PixInsight main window: the
// largest visible top-level window of this process that contains the given x.
// False if it is unknown, e.g. on Wayland.
bool MainWindowRightEdge( int x, int& rightEdge )
{
   struct Search
   {
      int x;
      int right = 0;
      int64 area = 0;

      void Check( int left, int width, int height )
      {
         if ( x >= left && x < left + width && int64( width )*height > area )
         {
            area = int64( width )*height;
            right = left + width;
         }
      }
   } search{ x };

#if defined( __PCL_MACOSX )
   id application = CocoaSend<id>( reinterpret_cast<id>( objc_getClass( "NSApplication" ) ), "sharedApplication" );
   id windows = CocoaSend<id>( application, "windows" );
   unsigned long count = CocoaSend<unsigned long>( windows, "count" );
   for ( unsigned long i = 0; i < count; ++i )
   {
      id window = CocoaSend<id>( windows, "objectAtIndex:", i );
      if ( CocoaSend<BOOL>( window, "isVisible" ) )
      {
         CGRect r = CocoaRect( window, "frame" );
         search.Check( int( r.origin.x ), int( r.size.width ), int( r.size.height ) );
      }
   }
#elif defined( __PCL_WINDOWS )
   EnumWindows(
      []( HWND window, LPARAM data ) -> BOOL
      {
         DWORD process = 0;
         GetWindowThreadProcessId( window, &process );
         RECT r;
         POINT origin = { 0, 0 };
         // The client area, since the frame has invisible borders.
         if ( process == GetCurrentProcessId() && IsWindowVisible( window ) && !IsIconic( window )
           && GetClientRect( window, &r ) && ClientToScreen( window, &origin ) )
            reinterpret_cast<Search*>( data )->Check( int( origin.x ), int( r.right ), int( r.bottom ) );
         return TRUE;
      }, reinterpret_cast<LPARAM>( &search ) );
#else
   Display* display = XOpenDisplay( nullptr );
   if ( display == nullptr )
      return false;
   // A window may vanish in the meantime. The default handler would terminate
   // the whole application then.
   auto previousHandler = XSetErrorHandler( []( Display*, XErrorEvent* ) { return 0; } );
   ::Window root = DefaultRootWindow( display );
   auto property = [display]( ::Window window, const char* name, long length, unsigned long& count )
   {
      Atom type;
      int format = 0;
      unsigned long remaining = 0;
      unsigned char* data = nullptr;
      count = 0;
      if ( XGetWindowProperty( display, window, XInternAtom( display, name, False ), 0, length, False,
                               AnyPropertyType, &type, &format, &count, &remaining, &data ) != Success || format != 32 )
         count = 0;
      return data;
   };
   unsigned long windowCount = 0;
   unsigned char* windows = property( root, "_NET_CLIENT_LIST", 4096, windowCount );
   for ( unsigned long i = 0; i < windowCount; ++i )
   {
      ::Window window = reinterpret_cast<const unsigned long*>( windows )[i];
      unsigned long pidCount = 0;
      unsigned char* pid = property( window, "_NET_WM_PID", 1, pidCount );
      bool own = pidCount == 1 && *reinterpret_cast<const unsigned long*>( pid ) == (unsigned long)( getpid() );
      if ( pid != nullptr )
         XFree( pid );
      XWindowAttributes attributes;
      int left = 0, top = 0;
      ::Window child;
      if ( own && XGetWindowAttributes( display, window, &attributes ) != 0 && attributes.map_state == IsViewable
        && XTranslateCoordinates( display, window, root, 0, 0, &left, &top, &child ) )
         search.Check( left, attributes.width, attributes.height );
   }
   if ( windows != nullptr )
      XFree( windows );
   XSync( display, False );
   XSetErrorHandler( previousHandler );
   XCloseDisplay( display );
#endif

   rightEdge = search.right;
   return search.area > 0;
}

// True while the user may be dragging or resizing a window.
bool IsMouseButtonPressed()
{
#if defined( __PCL_MACOSX )
   return CGEventSourceButtonState( kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft );
#elif defined( __PCL_WINDOWS )
   return ((GetAsyncKeyState( VK_LBUTTON ) | GetAsyncKeyState( VK_RBUTTON )) & 0x8000) != 0;
#else
   Display* display = XOpenDisplay( nullptr );
   if ( display == nullptr )
      return false;
   ::Window root, child;
   int rootX, rootY, x, y;
   unsigned int mask = 0;
   XQueryPointer( display, DefaultRootWindow( display ), &root, &child, &rootX, &rootY, &x, &y, &mask );
   XCloseDisplay( display );
   return (mask & (Button1Mask | Button3Mask)) != 0;
#endif
}

void RestoreVisiblePosition( Control& window, const pcl::Point* savedPosition )
{
   pcl::Rect windowRect = window.FrameRect();
   if ( savedPosition != nullptr )
   {
      windowRect.x1 = savedPosition->x + windowRect.Width();
      windowRect.y1 = savedPosition->y + windowRect.Height();
      windowRect.x0 = savedPosition->x;
      windowRect.y0 = savedPosition->y;
   }

   std::vector<DisplayArea> displays = ActiveDisplays();
   if ( displays.empty() )
      return;

   for ( const DisplayArea& display : displays )
   {
      const pcl::Rect& r = display.bounds;
      int visibleWidth = Min( windowRect.x1, r.x1 ) - Max( windowRect.x0, r.x0 );
      int visibleHeight = Min( windowRect.y1, r.y1 ) - Max( windowRect.y0, r.y0 );
      if ( visibleWidth >= Min( 64, windowRect.Width() ) && visibleHeight >= Min( 32, windowRect.Height() ) )
      {
         if ( savedPosition != nullptr )
            window.Move( *savedPosition );
         return;
      }
   }

   const pcl::Rect& primary = displays.front().bounds;
   window.Move( primary.x0 + (primary.Width() - windowRect.Width())/2,
                primary.y0 + (primary.Height() - windowRect.Height())/2 );
}

// The position of a window in the upper right corner of the display that shows
// the largest part of it, or of the primary display if none does. False if the
// displays are unknown.
bool TopRightPosition( const pcl::Rect& windowRect, pcl::Point& position )
{
   std::vector<DisplayArea> displays = ActiveDisplays();
   if ( displays.empty() )
      return false;

   const DisplayArea* best = &displays.front();
   int64 bestArea = 0;
   for ( const DisplayArea& display : displays )
   {
      const pcl::Rect& r = display.bounds;
      int64 width = Min( windowRect.x1, r.x1 ) - Max( windowRect.x0, r.x0 );
      int64 height = Min( windowRect.y1, r.y1 ) - Max( windowRect.y0, r.y0 );
      if ( width > 0 && height > 0 && width*height > bestArea )
      {
         best = &display;
         bestArea = width*height;
      }
   }
   position.x = Max( best->workArea.x0, best->workArea.x1 - windowRect.Width() );
   position.y = best->workArea.y0;
   return true;
}

const char* const SearchIconSVG =
   "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='32' viewBox='0 0 32 32'>"
   "<circle cx='13' cy='13' r='9' fill='none' stroke='#58a6ff' stroke-width='3'/>"
   "<path d='m20 20 8 8' stroke='#58a6ff' stroke-width='3' stroke-linecap='round'/>"
   "</svg>";

enum class EntryType
{
   Process,
   Script
};

// Entries are heap-allocated and never copied or moved: pcl::Bitmap handles
// obtained from the core must not be duplicated and released again, otherwise
// the core throws from ~UIObject() and PixInsight terminates.
struct SearchEntry
{
   EntryType type;
   IsoString processId;
   String scriptPath;
   String iconPath;
   String label;
   Bitmap icon;
};

class FinderModule : public MetaModule
{
public:
   IsoString Name() const override
   {
      return "Finder";
   }

   const char* Version() const override
   {
      return PCL_MODULE_VERSION( MODULE_VERSION_MAJOR,
                                 MODULE_VERSION_MINOR,
                                 MODULE_VERSION_REVISION,
                                 MODULE_VERSION_BUILD,
                                 MODULE_VERSION_LANGUAGE );
   }

   void OnLoad() override;
};

class FinderInterface;

class FinderInstance : public ProcessImplementation
{
public:
   FinderInstance( const MetaProcess* m ) : ProcessImplementation( m )
   {
   }

   FinderInstance( const FinderInstance& x ) : ProcessImplementation( x )
   {
   }

   void Assign( const ProcessImplementation& ) override
   {
   }

   bool CanExecuteOn( const View&, String& whyNot ) const override
   {
      whyNot = "Finder is a user interface and cannot be applied to an image.";
      return false;
   }

   bool CanExecuteGlobal( String& ) const override
   {
      return true;
   }

   // Global execution opens the search window.
   bool ExecuteGlobal() override;

   bool IsHistoryUpdater( const View& ) const override
   {
      return false;
   }
};

class FinderProcess : public MetaProcess
{
public:
   IsoString Id() const override
   {
      return "Finder";
   }

   IsoString Categories() const override
   {
      return "Tricx";
   }

   String Description() const override
   {
      return "Search and launch installed processes and PJSR scripts.";
   }

   IsoString IconImageSVG() const override
   {
      return SearchIconSVG;
   }

   ProcessInterface* DefaultInterface() const override;

   bool CanProcessViews() const override
   {
      return false;
   }

   // The PixInsight core rejects processes without any execution capability.
   bool CanProcessGlobal() const override
   {
      return true;
   }

   ProcessImplementation* Create() const override
   {
      return new FinderInstance( this );
   }

   ProcessImplementation* Clone( const ProcessImplementation& p ) const override
   {
      return new FinderInstance( static_cast<const FinderInstance&>( p ) );
   }

   bool CanProcessCommandLines() const override
   {
      return true;
   }

   // "Finder" opens the search window; "Finder --startup" (startup script)
   // opens it only if the option Open at startup is enabled.
   int ProcessCommandLine( const StringList& argv ) const override;
};

FinderProcess* TheFinderProcess = nullptr;
FinderInterface* TheFinderInterface = nullptr;

void AddUniquePath( std::vector<String>& paths, const String& path )
{
   if ( !path.IsEmpty() && File::DirectoryExists( path ) &&
        std::find( paths.begin(), paths.end(), path ) == paths.end() )
      paths.push_back( File::FullPath( path ) );
}

std::vector<String> ScriptSearchPaths()
{
   std::vector<String> paths;
   // The standard script folder of the running installation, on every platform.
   AddUniquePath( paths, PixInsightSettings::GlobalString( "Application/SrcDirectory" ) + "/scripts" );

   String home = File::HomeDirectory();
   AddUniquePath( paths, home + "/PixInsight/Scripts" );
   AddUniquePath( paths, home + "/Documents/PixInsight/Scripts" );

   // Additional roots can be provided as a list, separated as PATH is: by
   // semicolons on Windows (drive letters contain colons), else by colons.
#ifdef __PCL_WINDOWS
   const char listSeparator = ';';
#else
   const char listSeparator = ':';
#endif
   if ( const char* extraPaths = std::getenv( "PIXINSIGHT_SCRIPT_PATHS" ) )
   {
      String list( extraPaths );
      while ( !list.IsEmpty() )
      {
         String path;
         size_type separator = list.FindFirst( listSeparator );
         if ( separator == String::notFound )
         {
            path = list;
            list.Clear();
         }
         else
         {
            path = list.Substring( 0, separator );
            list = list.Substring( separator + 1 );
         }
         AddUniquePath( paths, path.Trimmed() );
      }
   }
   return paths;
}

String FindFileRecursive( const String& directory, const String& fileName )
{
   if ( File::Exists( directory + '/' + fileName ) )
      return directory + '/' + fileName;

   FindFileInfo info;
   for ( File::Find search( directory + "/*" ); search.NextItem( info ); )
      if ( info.IsDirectory() && info.name != "." && info.name != ".." && !info.IsSymbolicLink() )
      {
         String path = FindFileRecursive( directory + '/' + info.name, fileName );
         if ( !path.IsEmpty() )
            return path;
      }
   return String();
}

// Whether a script declares a #feature-id directive. PixInsight lists only
// such scripts as features; other .js files are mostly modules included by a
// main script and fail when run on their own.
bool IsFeatureScript( const IsoStringList& lines )
{
   for ( const IsoString& line : lines )
      if ( line.Trimmed().StartsWith( "#feature-id" ) )
         return true;
   return false;
}

// Resolves the #feature-icon directive of a script. Returns an empty string
// if the script declares no icon or the icon file does not exist.
String ScriptIconPath( const String& scriptPath, const IsoStringList& lines )
{
   IsoString iconSpec;
   for ( const IsoString& line : lines )
   {
      IsoString directive = line.Trimmed();
      if ( directive.StartsWith( "#feature-icon" ) )
      {
         iconSpec = directive.Substring( 13 ).Trimmed();
         if ( !iconSpec.IsEmpty() )
            break;
      }
   }
   if ( iconSpec.IsEmpty() )
      return String();

   String spec = iconSpec.UTF8ToUTF16();
   const String scriptIconsPrefix = "@script_icons_dir/";
   if ( spec.StartsWith( scriptIconsPrefix ) )
   {
      // Standard script icons live in <rsc>/icons/script, often inside a
      // per-script subdirectory that the directive does not name.
      String iconsDir = PixInsightSettings::GlobalString( "Application/RscDirectory" ) + "/icons/script";
      if ( !File::DirectoryExists( iconsDir ) )
         return String();
      String relativePath = spec.Substring( scriptIconsPrefix.Length() );
      if ( File::Exists( iconsDir + '/' + relativePath ) )
         return iconsDir + '/' + relativePath;
      return FindFileRecursive( iconsDir, File::ExtractNameAndExtension( relativePath ) );
   }

   String path = spec.StartsWith( '/' ) ? spec : File::ExtractDrive( scriptPath ) + File::ExtractDirectory( scriptPath ) + '/' + spec;
   return File::Exists( path ) ? path : String();
}

void EnumerateScripts( const String& directory, std::vector<std::unique_ptr<SearchEntry>>& entries )
{
   StringList subdirectories;
   FindFileInfo info;
   for ( File::Find search( directory + "/*" ); search.NextItem( info ); )
   {
      if ( info.name == "." || info.name == ".." || info.IsSymbolicLink() )
         continue;

      String path = directory + '/' + info.name;
      if ( info.IsDirectory() )
      {
         subdirectories.Add( path );
         continue;
      }

      String extension = File::ExtractExtension( info.name );
      bool isJavaScript = extension.FindFirstIC( ".js" ) == 0 && extension.Length() == 3;
      if ( isJavaScript || (extension.FindFirstIC( ".scp" ) == 0 && extension.Length() == 4) )
      {
         String scriptPath = File::FullPath( path );
         bool alreadyIndexed = std::any_of( entries.begin(), entries.end(),
            [&scriptPath]( const std::unique_ptr<SearchEntry>& entry )
            {
               return entry->type == EntryType::Script && entry->scriptPath == scriptPath;
            } );
         if ( alreadyIndexed )
            continue;

         IsoStringList lines;
         try
         {
            File::ReadTextFile( scriptPath ).Break( lines, '\n' );
         }
         catch ( ... )
         {
         }
         if ( isJavaScript && !IsFeatureScript( lines ) )
            continue;

         auto entry = std::make_unique<SearchEntry>();
         entry->type = EntryType::Script;
         entry->scriptPath = scriptPath;
         try
         {
            entry->iconPath = ScriptIconPath( scriptPath, lines );
         }
         catch ( ... )
         {
         }
         entry->label = File::ExtractName( info.name );
         entries.push_back( std::move( entry ) );
      }
   }

   for ( const String& subdirectory : subdirectories )
      EnumerateScripts( subdirectory, entries );
}

class FinderInterface : public ProcessInterface
{
public:
   IsoString Id() const override
   {
      return "Finder";
   }

   MetaProcess* Process() const override
   {
      return TheFinderProcess;
   }

   IsoString IconImageSVG() const override
   {
      return SearchIconSVG;
   }

   // Drag object (blue triangle): an instance opens the search window when
   // executed, e.g. from a process icon. The options live in the preferences
   // dialog, so the window itself only holds the search line and results.
   // Browse Documentation opens doc/tools/Finder/Finder.html.
   InterfaceFeatures Features() const override
   {
      return InterfaceFeature::DragObject | InterfaceFeature::BrowseDocumentationButton | InterfaceFeature::PreferencesButton;
   }

   void EditPreferences() override
   {
      PreferencesDialog dialog;
      if ( dialog.Execute() == StdDialogCode::Ok )
      {
         m_keepTopRight = KeepTopRight(); // applied by the focus timer
         if ( StartupScriptMissing() )
            ShowStartupScriptHint();
      }
   }

   ProcessImplementation* NewProcess() const override
   {
      return new FinderInstance( TheFinderProcess );
   }

   // Instances have no parameters; importing one (e.g. by double-clicking a
   // process icon) just opens the window instead of triggering a core error.
   bool CanImportInstances() const override
   {
      return true;
   }

   bool ImportProcess( const ProcessImplementation& ) override
   {
      return true;
   }

   bool Launch( const MetaProcess&, const ProcessImplementation* instance, bool& dynamic, unsigned& ) override
   {
      dynamic = false;
      // Opened from a process icon (blue triangle): close again after launching.
      m_launchedFromInstance = instance != nullptr || m_executingInstance;
      try
      {
         if ( m_gui == nullptr )
         {
            InitializeControls();
            m_visibilityCheckPending = true;
         }

         // Loaded once per session so that icon bitmaps are never released.
         if ( m_entries.empty() )
         {
            LoadEntries();
            RefreshResults();
         }

         WarnStartupScriptMissing();

         Show();
         Expand();
         m_gui->search.SelectAll();
         m_gui->search.Focus();
         return true;
      }
      ERROR_HANDLER
      return false;
   }

   // Called when a Finder instance is executed.
   bool LaunchFromInstance()
   {
      m_executingInstance = true;
      bool ok = ProcessInterface::Launch();
      m_executingInstance = false;
      return ok;
   }

   // Only called upon module unload, when the window may already be hidden or
   // gone. The geometry is therefore saved whenever it changes; this is just a
   // last update while the window is still in a valid state.
   void SaveSettings() const override
   {
      if ( m_gui != nullptr && m_savePositionEnabled && IsVisible() )
      {
         SaveWindowPosition( Position() );
         SaveWindowWidth();
      }
   }

   static bool MinimizeWithoutFocus()
   {
      bool minimize = true;
      Settings::Read( MinimizeKey(), minimize );
      return minimize;
   }

   static bool CloseAfterLaunch()
   {
      bool closeAfterLaunch = false;
      Settings::Read( CloseAfterLaunchKey(), closeAfterLaunch );
      return closeAfterLaunch;
   }

   static bool KeepTopRight()
   {
      bool keepTopRight = false;
      Settings::Read( KeepTopRightKey(), keepTopRight );
      return keepTopRight;
   }

   static bool OpenAtStartup()
   {
      bool openAtStartup = false;
      Settings::Read( OpenAtStartupKey(), openAtStartup );
      return openAtStartup;
   }

   // Called from OnLoad(). The core is still starting up then, so the window
   // is opened from a timer once the event loop is running.
   //
   // Since version 1.9.6 the core regards OnLoad() as part of the module's
   // installation and rejects StartTimer() there (API error 0x006c). On these
   // versions the startup script etc/startup/Finder.scp runs the command
   // "Finder --startup" instead, when all modules have been installed.
   void ScheduleStartupLaunch()
   {
      if ( TimersAllowedInOnLoad() )
         if ( OpenAtStartup() )
            StartStartupTimer();
   }

   // Called for the command "Finder --startup".
   void StartupCommand()
   {
      if ( OpenAtStartup() && !TimersAllowedInOnLoad() )
         StartStartupTimer();
   }

private:
   class PreferencesDialog : public Dialog
   {
   public:
      PreferencesDialog()
      {
         openAtStartup.SetText( "Open at startup" );
         openAtStartup.SetToolTip( "Open Finder automatically when PixInsight starts." );
         openAtStartup.SetChecked( OpenAtStartup() );

         closeAfterLaunch.SetText( "Close after launch" );
         closeAfterLaunch.SetToolTip( "Close Finder after launching a process or script with the Return key. "
                                      "Otherwise the window stays open as a narrow search line." );
         closeAfterLaunch.SetChecked( CloseAfterLaunch() );

         minimize.SetText( "Minimize" );
         minimize.SetToolTip( "Shrink Finder to a narrow search line while it does not have the focus." );
         minimize.SetChecked( MinimizeWithoutFocus() );

         keepTopRight.SetText( "Keep in top right corner" );
         keepTopRight.SetToolTip( "Always place Finder in the top right corner of its screen, also after the screen "
                                  "resolution has changed. Drag the window to another screen to keep it there. "
                                  "In contained windowing mode: in the top right corner of the workspace." );
         keepTopRight.SetChecked( KeepTopRight() );

         ok.SetText( "OK" );
         ok.SetDefault();
         ok.OnClick( (Button::click_event_handler)&PreferencesDialog::e_Click, *this );
         cancel.SetText( "Cancel" );
         cancel.OnClick( (Button::click_event_handler)&PreferencesDialog::e_Click, *this );

         buttons.AddStretch();
         buttons.Add( ok );
         buttons.Add( cancel );
         buttons.SetSpacing( 8 );

         sizer.SetMargin( 8 );
         sizer.SetSpacing( 6 );
         sizer.Add( openAtStartup );
         sizer.Add( closeAfterLaunch );
         sizer.Add( minimize );
         sizer.Add( keepTopRight );
         sizer.AddSpacing( 8 );
         sizer.Add( buttons );
         SetSizer( sizer );

         SetWindowTitle( "Finder Preferences" );
         AdjustToContents();
         SetFixedSize();
      }

   private:
      CheckBox openAtStartup;
      CheckBox closeAfterLaunch;
      CheckBox minimize;
      CheckBox keepTopRight;
      PushButton ok;
      PushButton cancel;
      HorizontalSizer buttons;
      VerticalSizer sizer;

      void e_Click( Button& sender, bool )
      {
         if ( sender == ok )
         {
            Settings::Write( OpenAtStartupKey(), openAtStartup.IsChecked() );
            Settings::Write( CloseAfterLaunchKey(), closeAfterLaunch.IsChecked() );
            Settings::Write( MinimizeKey(), minimize.IsChecked() );
            Settings::Write( KeepTopRightKey(), keepTopRight.IsChecked() );
            Ok();
         }
         else
            Cancel();
      }
   };

   struct GUIData
   {
      Edit search;
      TreeBox results;
      VerticalSizer sizer;

      explicit GUIData( FinderInterface& parent )
         : search( String(), parent )
         , results( parent )
      {
      }
   };

   std::unique_ptr<GUIData> m_gui;
   std::unique_ptr<Timer> m_startupTimer;
   std::unique_ptr<Timer> m_focusTimer;
   std::unique_ptr<Timer> m_launchTimer;
   bool m_launchPending = false;
   bool m_pendingClose = false;
   EntryType m_pendingType = EntryType::Process;
   IsoString m_pendingProcessId;
   String m_pendingScriptPath;
   bool m_windowActive = true;
   bool m_launchedFromInstance = false;
   bool m_executingInstance = false;
   bool m_startupScriptChecked = false;
   static constexpr const char* StartupScriptURL = "https://github.com/Trickx/PI-Finder/releases";
   bool m_startupShowPending = false;
   int m_startupShowTicks = 0;
   int m_startupShowRetries = 0;
   static constexpr int StartupShowTicks = 4;      // focus timer ticks (4 x 0.25 s)
   static constexpr int MaxStartupShowRetries = 5;
   bool m_visibilityCheckPending = false;
   bool m_savePositionEnabled = false;
   bool m_keepTopRight = false;
   int m_topRightTicks = 0;            // since the displays were last checked
   pcl::Rect m_topRightFrame = pcl::Rect( 0 );     // window at that check
   pcl::Point m_topRightTarget = pcl::Point( 0 );  // last requested position
   int m_topRightAttempts = 0;
   static constexpr int TopRightCheckTicks = 4;    // focus timer ticks (4 x 0.25 s)
   static constexpr int MaxTopRightAttempts = 3;
   bool m_collapsed = false;
   int m_expandedWidth = 0;
   int m_candidateWidth = 0;
   bool m_resultsHeightMeasured = false;
   bool m_resultsShown = true;
   // The result list is folded away while Finder has no focus; the query and
   // the results are kept and reappear when the focus returns.
   bool m_resultsFolded = false;

   static constexpr int VisibleResultRows = 3;
   static constexpr int ExpandedSearchWidth = 100;
   static constexpr int CollapsedSearchWidth = 100;

   void SetResultsHeight( int height )
   {
      m_gui->results.SetFixedHeight( height );
      UpdateWindowHeight();
   }

   // The window height follows the result list; only its width is resizable.
   // AdjustToContents() also sets the width to its natural size, so the
   // previous width is restored exactly (the layout's minimum still applies).
   void UpdateWindowHeight()
   {
      if ( m_collapsed )
         return;
      int width = Width();
      SetVariableHeight();
      AdjustToContents();
      SetFixedHeight();
      Resize( width, Height() );
   }

   // Without focus the window shrinks to a narrow search line.
   void Collapse()
   {
      if ( m_collapsed )
         return;
      m_collapsed = true;
      // The expanded width is tracked by TrackExpandedWidth(); Width() may
      // still be stale here, e.g. right after the width was restored.
      if ( m_expandedWidth <= 0 )
         m_expandedWidth = Width();
      m_gui->results.Hide();
      m_gui->search.SetScaledMinWidth( CollapsedSearchWidth );
      SetVariableSize();
      AdjustToContents();
      SetFixedSize();
   }

   void Expand()
   {
      if ( !m_collapsed )
         return;
      m_collapsed = false;
      m_gui->search.SetScaledMinWidth( ExpandedSearchWidth );
      m_resultsFolded = false;
      m_gui->results.SetVisible( ResultsVisible() );
      SetVariableSize();
      AdjustToContents();
      SetFixedHeight();
      if ( m_expandedWidth > 0 )
         Resize( m_expandedWidth, Height() );
      m_gui->search.Focus();
   }

   bool ResultsVisible() const
   {
      return m_resultsShown && !m_collapsed && !m_resultsFolded;
   }

   // Focus lost with a query: only the height shrinks to the search line;
   // the width, the query and the result list stay as they are.
   void FoldResults()
   {
      if ( m_resultsFolded || m_collapsed || !m_resultsShown )
         return;
      m_resultsFolded = true;
      m_gui->results.Hide();
      UpdateWindowHeight();
   }

   void UnfoldResults()
   {
      if ( !m_resultsFolded )
         return;
      m_resultsFolded = false;
      m_gui->results.SetVisible( ResultsVisible() );
      UpdateWindowHeight();
   }

   void ClearSearch()
   {
      m_resultsFolded = false;
      m_gui->search.Clear();
      m_gui->search.Focus();
      RefreshResults();
   }

   static IsoString MinimizeKey()
   {
      return "Interfaces/Finder/Minimize";
   }

   static IsoString CloseAfterLaunchKey()
   {
      return "Interfaces/Finder/CloseAfterLaunch";
   }

   static IsoString KeepTopRightKey()
   {
      return "Interfaces/Finder/KeepTopRight";
   }

   static IsoString OpenAtStartupKey()
   {
      return "Interfaces/Finder/OpenAtStartup";
   }

   void SaveWindowPosition( const pcl::Point& position ) const
   {
      IsoString key = SettingsKey() + "Geometry/";
      Settings::Write( key + "Left", position.x );
      Settings::Write( key + "Top", position.y );
   }

   // The height follows the result list, so only the (expanded) width is
   // stored, in logical pixels.
   static IsoString WidthKey()
   {
      return "Interfaces/Finder/Geometry/ExpandedWidth";
   }

   static constexpr int DefaultWidth = ExpandedSearchWidth + 2*8;

   void SaveWindowWidth() const
   {
      if ( m_expandedWidth > 0 )
         Settings::Write( WidthKey(), PhysicalPixelsToLogical( m_expandedWidth ) );
   }

   void RestoreWindowWidth()
   {
      int width = DefaultWidth;
      Settings::Read( WidthKey(), width );
      m_expandedWidth = LogicalPixelsToPhysical( Max( width, DefaultWidth ) );
      m_candidateWidth = 0;
      if ( !m_collapsed )
         Resize( m_expandedWidth, Height() );
   }

   // Called from the focus timer. Resize events are not used to store the
   // width: on macOS they arrive asynchronously, so the intermediate sizes of
   // collapsing, expanding and layout updates cannot be told apart from user
   // resizes. A width is only taken over once the expanded window has kept it
   // for two consecutive timer ticks; all programmatic changes are completed
   // within a single event handler.
   void TrackExpandedWidth()
   {
      if ( !m_savePositionEnabled || m_collapsed )
      {
         m_candidateWidth = 0;
         return;
      }
      int width = Width();
      if ( width <= 0 )
         return;
      if ( width != m_candidateWidth )
      {
         m_candidateWidth = width;
         return;
      }
      if ( width != m_expandedWidth )
      {
         m_expandedWidth = width;
         SaveWindowWidth();
      }
   }

   // In contained windowing mode (since PixInsight 1.9.6, and the default) the
   // window lives inside the main window, so screen coordinates do not apply to
   // it. A change of the setting takes effect at the next start, hence it is
   // read only once.
   static bool ContainedWindows()
   {
      static const bool contained = !TimersAllowedInOnLoad()/*1.9.6 or later*/ &&
                                    PixInsightSettings::GlobalFlag( "MainWindow/ContainedWindows" );
      return contained;
   }

   // The position in the upper right corner of the workspace. In this mode
   // (measured with 1.9.6) Position() and Move() are relative to the workspace,
   // while FrameRect() is the client area relative to the decorated window, so
   // its left edge is the width of the border. PCL does not report the size of
   // the workspace; it ends at the right edge of the main window.
   bool ContainedTopRightPosition( pcl::Point& position ) const
   {
      pcl::Point client = LocalToGlobal( pcl::Point( 0, 0 ) );
      int rightEdge;
      if ( !MainWindowRightEdge( client.x, rightEdge ) )
         return false;
      int border = FrameRect().x0;
      if ( border < 0 || border > LogicalPixelsToPhysical( 16 ) )
         border = LogicalPixelsToPhysical( 3 );
      int workspaceLeft = client.x - border - Position().x;
      position.x = Max( 0, rightEdge - workspaceLeft - Width() - 2*border );
      position.y = 0;
      return true;
   }

   // Called from the focus timer. PCL reports no display changes, so they are
   // polled: at once if the window was moved or resized, otherwise every second.
   void UpdateTopRightPosition()
   {
      if ( !m_keepTopRight )
         return;
      pcl::Point origin = Position();
      pcl::Rect size = FrameRect();
      pcl::Rect frame( origin.x, origin.y, origin.x + size.Width(), origin.y + size.Height() );
      bool frameChanged = frame != m_topRightFrame;
      if ( !frameChanged && ++m_topRightTicks < TopRightCheckTicks )
         return;
      // Do not pull the window away while it is being dragged or resized.
      if ( IsMouseButtonPressed() )
         return;
      m_topRightTicks = 0;
      m_topRightFrame = frame;

      pcl::Point target;
      if ( !(ContainedWindows() ? ContainedTopRightPosition( target ) : TopRightPosition( frame, target )) )
         return;
      // A window manager may refuse the exact position; do not fight it.
      if ( frameChanged || target != m_topRightTarget )
         m_topRightAttempts = 0;
      m_topRightTarget = target;
      if ( origin == target || m_topRightAttempts >= MaxTopRightAttempts )
         return;
      ++m_topRightAttempts;
      Move( target );
   }

   std::vector<std::unique_ptr<SearchEntry>> m_entries;

   void InitializeControls()
   {
      m_gui = std::make_unique<GUIData>( *this );
      m_keepTopRight = KeepTopRight();

      m_gui->search.SetScaledMinWidth( ExpandedSearchWidth );
      m_gui->search.OnGetFocus( (Control::event_handler)&FinderInterface::e_SearchGetFocus, *this );
      m_gui->search.OnTextUpdated(
         (Edit::text_event_handler)&FinderInterface::e_TextUpdated, *this );
      m_gui->search.OnKeyPress(
         (Control::keyboard_event_handler)&FinderInterface::e_KeyPress, *this );

      m_gui->results.SetNumberOfColumns( 1 );
      m_gui->results.HideHeader();
      m_gui->results.DisableRootDecoration();
      m_gui->results.DisableMultipleSelections();
      m_gui->results.EnableAlternateRowColor();
      m_gui->results.SetScaledIconSize( 16 );
      m_gui->results.SetScaledMinWidth( ExpandedSearchWidth );
      m_gui->results.OnNodeActivated(
         (TreeBox::node_event_handler)&FinderInterface::e_NodeActivated, *this );
      m_gui->results.OnKeyPress(
         (Control::keyboard_event_handler)&FinderInterface::e_KeyPress, *this );

      m_gui->sizer.SetMargin( 8 );
      m_gui->sizer.SetSpacing( 6 );
      m_gui->sizer.Add( m_gui->search );
      m_gui->sizer.Add( m_gui->results, 100 );
      SetSizer( m_gui->sizer );
      SetWindowTitle( "Finder" );
      OnMove( (Control::move_event_handler)&FinderInterface::e_WindowMoved, *this );
      AdjustToContents();
      RestoreWindowWidth();

      // Estimated until the first result row can be measured.
      int rowHeight = Max( m_gui->results.Font().Height(), LogicalPixelsToPhysical( 16 ) ) + LogicalPixelsToPhysical( 4 );
      SetResultsHeight( VisibleResultRows * rowHeight + LogicalPixelsToPhysical( 4 ) );

      // PCL provides no window activation event, so the focus is polled.
      m_focusTimer = std::make_unique<Timer>();
      m_focusTimer->SetInterval( 0.25 );
      m_focusTimer->SetPeriodic();
      m_focusTimer->OnTimer( (Timer::timer_event_handler)&FinderInterface::e_FocusTimer, *this );
      m_focusTimer->Start();
   }

   void LoadEntries()
   {
      for ( const pcl::Process& process : pcl::Process::AllProcesses() )
      {
         auto entry = std::make_unique<SearchEntry>();
         entry->type = EntryType::Process;
         entry->processId = process.Id();
         entry->label = process.Id();
         entry->icon = process.SmallIcon();
         if ( entry->icon.IsNull() )
            entry->icon = process.Icon();
         m_entries.push_back( std::move( entry ) );
      }

      size_type firstScript = m_entries.size();
      for ( const String& path : ScriptSearchPaths() )
         EnumerateScripts( path, m_entries );

      // Scripts show their #feature-icon; scripts without a (loadable) icon
      // fall back to a core-provided document icon.
      int iconSize = m_gui->results.LogicalPixelsToPhysical( 16 );
      for ( size_type i = firstScript; i < m_entries.size(); ++i )
      {
         SearchEntry& entry = *m_entries[i];
         if ( !entry.iconPath.IsEmpty() )
            try
            {
               if ( File::ExtractExtension( entry.iconPath ).CompareIC( ".svg" ) == 0 )
                  entry.icon = Bitmap::FromSVGFile( entry.iconPath, iconSize, iconSize );
               else
               {
                  entry.icon = Bitmap( entry.iconPath );
                  if ( !entry.icon.IsEmpty() && (entry.icon.Width() != iconSize || entry.icon.Height() != iconSize) )
                     entry.icon = entry.icon.ScaledToSize( iconSize, iconSize );
               }
            }
            catch ( ... )
            {
               entry.icon = Bitmap();
            }

         if ( entry.icon.IsNull() || entry.icon.IsEmpty() )
         {
            entry.icon = Bitmap( ScaledResource( ":/icons/document.png" ) );
            if ( entry.icon.IsEmpty() )
               Console().WarningLn( "<end><cbr>** Finder: script icon resource could not be loaded." );
         }
      }

      std::sort( m_entries.begin(), m_entries.end(),
         []( const std::unique_ptr<SearchEntry>& a, const std::unique_ptr<SearchEntry>& b )
         {
            int order = a->label.CompareIC( b->label );
            if ( order != 0 )
               return order < 0;
            return a->type < b->type;
         } );
   }

   // Each tree node's index equals the position of its entry in m_visibleEntries.
   std::vector<size_type> m_visibleEntries;

   void RefreshResults()
   {
      String query = m_gui->search.Text().Trimmed();
      m_gui->results.DisableUpdates();
      m_gui->results.Clear();
      m_visibleEntries.clear();

      if ( !query.IsEmpty() )
         for ( size_type i = 0; i < m_entries.size(); ++i )
         {
            const SearchEntry& entry = *m_entries[i];
            // Only the process or script name is searched.
            if ( entry.label.FindFirstIC( query ) == String::notFound )
               continue;

            m_visibleEntries.push_back( i );
            TreeBox::Node* node = new TreeBox::Node( m_gui->results );
            node->SetText( 0, entry.label );
            node->SetIcon( 0, entry.icon );
            node->SetToolTip( 0, (entry.type == EntryType::Script) ? entry.scriptPath : String( entry.processId ) );
         }

      if ( m_gui->results.NumberOfChildren() > 0 )
         m_gui->results.SetCurrentNode( m_gui->results.Child( 0 ) );
      m_gui->results.EnableUpdates();

      // The result list is only shown while there is a query.
      if ( m_resultsShown == query.IsEmpty() )
      {
         m_resultsShown = !query.IsEmpty();
         m_gui->results.SetVisible( ResultsVisible() );
         UpdateWindowHeight();
      }

      if ( !m_resultsHeightMeasured && m_gui->results.NumberOfChildren() > 0 )
      {
         int rowHeight = m_gui->results.NodeRect( m_gui->results.Child( 0 ) ).Height();
         int frame = m_gui->results.Height() - m_gui->results.Viewport().Height();
         if ( rowHeight > 0 && frame >= 0 && frame <= LogicalPixelsToPhysical( 16 ) )
         {
            m_resultsHeightMeasured = true;
            SetResultsHeight( VisibleResultRows * rowHeight + frame );
         }
      }
   }

   void MoveSelection( int delta )
   {
      int count = m_gui->results.NumberOfChildren();
      if ( count == 0 )
         return;
      int index = 0;
      if ( const TreeBox::Node* current = m_gui->results.CurrentNode() )
         index = m_gui->results.ChildIndex( current ) + delta;
      index = Range( index, 0, count - 1 );
      m_gui->results.SetCurrentNode( m_gui->results.Child( index ) );
   }

   // The selected entry is only remembered here and launched from a timer,
   // once the key or activation event has returned. Launching directly from
   // the event handler deleted the result nodes while the TreeBox was still
   // dispatching their event, and ran scripts (with their modal dialogs) in a
   // nested event loop inside the search line's key handler.
   void ActivateCurrent( bool closeWindow = false )
   {
      if ( m_launchPending )
         return;
      const TreeBox::Node* current = m_gui->results.CurrentNode();
      if ( current == nullptr )
         return;
      int index = m_gui->results.ChildIndex( current );
      if ( index < 0 || size_type( index ) >= m_visibleEntries.size() )
         return;

      // Copied, so that nothing refers to the result list once it is cleared.
      const SearchEntry& entry = *m_entries[m_visibleEntries[size_type( index )]];
      m_pendingType = entry.type;
      m_pendingProcessId = entry.processId;
      m_pendingScriptPath = entry.scriptPath;
      m_pendingClose = closeWindow;
      m_launchPending = true;

      if ( m_launchTimer == nullptr )
      {
         m_launchTimer = std::make_unique<Timer>();
         m_launchTimer->SetSingleShot();
         m_launchTimer->SetInterval( 0 );
         m_launchTimer->OnTimer( (Timer::timer_event_handler)&FinderInterface::e_LaunchTimer, *this );
      }
      m_launchTimer->Start();
   }

   // Stops the focus timer for its lifetime and restarts it afterwards, also
   // when the launch throws.
   class FocusTimerPause
   {
   public:

      explicit FocusTimerPause( Timer* timer ) : m_timer( timer )
      {
         if ( m_timer != nullptr )
            m_timer->Stop();
      }

      ~FocusTimerPause()
      {
         try
         {
            if ( m_timer != nullptr )
               m_timer->Start();
         }
         catch ( ... )
         {
         }
      }

   private:

      Timer* m_timer;
   };

   // The search window either closes or stays open behind the launched
   // process or script, with an empty query and no result list.
   //
   // ExecuteScript() runs synchronously: a script's modal dialog runs a
   // nested event loop inside this timer handler. The focus timer would keep
   // firing in that loop and collapse/resize the Finder window as soon as the
   // dialog takes the focus; changing a top-level window's geometry there
   // crashed in Qt's Cocoa backing store flush (null pointer, which no
   // try/catch can intercept). So every change to the Finder window is made
   // before the launch, and the focus timer is paused until it returns.
   void LaunchPending()
   {
      FocusTimerPause pause( m_focusTimer.get() );

      ClearSearch();
      if ( m_pendingClose )
         Hide();
      else if ( MinimizeWithoutFocus() )
         Collapse();

      if ( m_pendingType == EntryType::Process )
      {
         if ( !pcl::Process( m_pendingProcessId ).Launch() )
            throw Error( "The process " + String( m_pendingProcessId ) + " could not be launched." );
      }
      else
         Console().ExecuteScript( m_pendingScriptPath );

      // The focus state changed while the timer was stopped; take it over
      // without treating it as a focus loss.
      m_windowActive = IsVisible() && IsActiveWindow();
   }

   // No exception may leave an event handler: the dispatcher does not catch
   // it, so it would reach the core and terminate PixInsight.
   // Periodic handlers only log, so that a persistent error cannot open one
   // message box after another.
   template <typename F>
   void Guarded( F f, bool showDialog = true )
   {
      try
      {
         f();
      }
      catch ( const Exception& error )
      {
         ShowError( error.Message(), showDialog );
      }
      catch ( const std::exception& error )
      {
         ShowError( String( error.what() ), showDialog );
      }
      catch ( ... )
      {
         ShowError( "Unknown error.", showDialog );
      }
   }

   static void ShowError( const String& message, bool showDialog )
   {
      try
      {
         Console().CriticalLn( "<end><cbr>** Finder: " + message );
         if ( showDialog )
            MessageBox( message, "Finder", StdIcon::Error ).Execute();
      }
      catch ( ... )
      {
      }
   }

   void e_LaunchTimer( Timer& )
   {
      Guarded( [this]() { LaunchPending(); } );
      m_launchPending = false;
   }

   // PixInsight does not accept update packages with files in its etc directory.
   // The packages therefore deliver the startup script with the documentation,
   // and the user has to copy it to etc/startup once.
   static String DeliveredScriptDirectory()
   {
      return PixInsightSettings::GlobalString( "Application/DocDirectory" ) + "/tools/Finder/startup";
   }

   static String StartupScriptDirectory()
   {
      return PixInsightSettings::GlobalString( "Application/EtcDirectory" ) + "/startup";
   }

   // True if Open at startup is enabled, but cannot work.
   static bool StartupScriptMissing()
   {
      if ( TimersAllowedInOnLoad() || !OpenAtStartup() )
         return false;
      String path = StartupScriptDirectory() + "/Finder";
      return !File::Exists( path + ".scp" ) || !File::Exists( path + ".xsgn" );
   }

   static void ShowStartupScriptHint()
   {
      String source = DeliveredScriptDirectory();
      String target = StartupScriptDirectory();
      bool delivered = File::Exists( source + "/Finder.scp" ) && File::Exists( source + "/Finder.xsgn" );
#ifdef __PCL_WINDOWS
      source = File::UnixPathToWindows( source );
      target = File::UnixPathToWindows( target );
      String command = "copy \"" + source + "\\Finder.*\" \"" + target + "\"";
      const char* where = "a command prompt opened with <i>Run as administrator</i>";
#else
      String command = "sudo cp \"" + source + "/Finder.scp\" \"" + source + "/Finder.xsgn\" \"" + target + "/\"";
      const char* where = "a terminal";
#endif
      String text = "<p><b>Open at startup</b> needs a startup script, which is not installed yet. "
                    "Since version 1.9.6, PixInsight requires it, and its update system cannot install it.</p>";
      if ( delivered )
      {
         // Also on the console, where it can be selected and copied.
         Console console;
         console.Show();
         console.NoteLn( "<end><cbr>* Finder: To install the startup script, run this command:" );
         console.WriteLn( "<raw>" + command + "</raw>" );
         text += "<p>1. Run this command in " + String( where ) + " (also on the process console, to copy it):<br/>"
                 + command + "</p>"
                 "<p>2. Restart PixInsight.</p>";
      }
      else
         text += "<p>1. Download <i>Finder.scp</i> and <i>Finder.xsgn</i> from<br/>"
                 + String( StartupScriptURL ) + "</p>"
                 "<p>2. Copy both files, unmodified, to<br/>"
                 + target + "</p>"
                 "<p>3. Restart PixInsight.</p>";
      MessageBox( text, "Finder", StdIcon::Information ).Execute();
   }

   // For users who enabled the option before the script was necessary: a note
   // on the console, once per session.
   void WarnStartupScriptMissing()
   {
      if ( m_startupScriptChecked )
         return;
      m_startupScriptChecked = true;
      if ( StartupScriptMissing() )
         Console().WarningLn( "<end><cbr>** Finder: Open at startup needs the startup script Finder.scp, which is not installed. "
                              "Open the Finder preferences and click OK for instructions." );
   }

   static bool TimersAllowedInOnLoad()
   {
      int major = PixInsightVersion::Major();
      int minor = PixInsightVersion::Minor();
      int release = PixInsightVersion::Release();
      if ( major != 1 )
         return major < 1;
      if ( minor != 9 )
         return minor < 9;
      return release < 6;
   }

   void StartStartupTimer()
   {
      m_startupTimer = std::make_unique<Timer>();
      m_startupTimer->SetSingleShot();
      m_startupTimer->SetInterval( 1.0 );
      m_startupTimer->OnTimer( (Timer::timer_event_handler)&FinderInterface::e_StartupTimer, *this );
      m_startupTimer->Start();
   }

   void e_StartupTimer( Timer& )
   {
      Guarded( [this]()
      {
         m_startupTimer->Stop();
         m_startupShowTicks = 0;
         m_startupShowRetries = 0;
         m_startupShowPending = true;
         ProcessInterface::Launch();
      } );
   }

   // During startup (seen in contained windowing mode) the core sometimes
   // accepts the launch but never shows the window: no show event, and
   // IsVisible() stays false. Called from the focus timer: if the window has
   // not appeared after a second, the launch is repeated a few times.
   void CheckStartupShow( bool visible )
   {
      if ( !m_startupShowPending )
         return;
      if ( visible )
      {
         m_startupShowPending = false;
         return;
      }
      if ( ++m_startupShowTicks < StartupShowTicks )
         return;
      if ( m_startupShowRetries >= MaxStartupShowRetries )
      {
         m_startupShowPending = false;
         return;
      }
      m_startupShowTicks = 0;
      ++m_startupShowRetries;
      ProcessInterface::Launch();
   }

   void e_FocusTimer( Timer& )
   {
      Guarded( [this]() { UpdateFocusState(); }, false/*showDialog*/ );
   }

   void UpdateFocusState()
   {
      bool restored = false;
      if ( m_visibilityCheckPending && IsVisible() )
      {
         m_visibilityCheckPending = false;
         restored = true;
         IsoString key = SettingsKey() + "Geometry/";
         pcl::Point savedPosition = Position();
         bool hasSavedPosition = Settings::Read( key + "Left", savedPosition.x ) &&
                                 Settings::Read( key + "Top", savedPosition.y );
         // Applied again once shown, in case the first Show() changed the size.
         RestoreWindowWidth();
         RestoreVisiblePosition( *this, hasSavedPosition ? &savedPosition : nullptr );
         m_savePositionEnabled = true;
         SaveWindowPosition( Position() );
      }
      bool visible = IsVisible();
      CheckStartupShow( visible );
      if ( !visible )
         return;
      // Right after a move the reported geometry may still be the old one,
      // which could select the wrong display.
      if ( !restored )
         UpdateTopRightPosition();
      TrackExpandedWidth();
      bool active = IsActiveWindow();
      if ( m_windowActive && !active )
      {
         if ( MinimizeWithoutFocus() )
            Collapse();
         else
            FoldResults();
      }
      else if ( !m_windowActive && active )
         UnfoldResults();
      m_windowActive = active;
   }

   void e_WindowMoved( Control&, const pcl::Point& newPosition, const pcl::Point& )
   {
      if ( m_savePositionEnabled )
         Guarded( [&]() { SaveWindowPosition( newPosition ); } );
   }

   // Clicking into the search line (or activating the window) expands it.
   void e_SearchGetFocus( Control& )
   {
      Guarded( [this]()
      {
         Expand();
         UnfoldResults();
      } );
   }

   void e_TextUpdated( Edit&, const String& )
   {
      Guarded( [this]()
      {
         // Typing means Finder has the focus, even before the timer notices.
         UnfoldResults();
         RefreshResults();
      } );
   }

   void e_NodeActivated( TreeBox&, TreeBox::Node&, int )
   {
      Guarded( [this]() { ActivateCurrent( m_launchedFromInstance ); } );
   }

   void e_KeyPress( Control&, int key, unsigned, bool& wantsKey )
   {
      wantsKey = true;
      Guarded( [&]()
      {
         switch ( key )
         {
         case KeyCode::Return:
            ActivateCurrent( m_launchedFromInstance || CloseAfterLaunch() );
            break;
         case KeyCode::Up:
            MoveSelection( -1 );
            break;
         case KeyCode::Down:
            MoveSelection( +1 );
            break;
         case KeyCode::PageUp:
            MoveSelection( -10 );
            break;
         case KeyCode::PageDown:
            MoveSelection( +10 );
            break;
         case KeyCode::Escape:
            // Escape only clears the query; the window is never closed by it.
            ClearSearch();
            break;
         default:
            wantsKey = false;
            break;
         }
      } );
   }
};

ProcessInterface* FinderProcess::DefaultInterface() const
{
   return TheFinderInterface;
}

int FinderProcess::ProcessCommandLine( const StringList& argv ) const
{
   if ( TheFinderInterface == nullptr )
      return 1;
   if ( argv.Contains( String( "--startup" ) ) )
   {
      TheFinderInterface->StartupCommand();
      return 0;
   }
   return TheFinderInterface->ProcessInterface::Launch() ? 0 : 1;
}

void FinderModule::OnLoad()
{
   if ( TheFinderInterface != nullptr )
      TheFinderInterface->ScheduleStartupLaunch();
}

bool FinderInstance::ExecuteGlobal()
{
   return TheFinderInterface != nullptr && TheFinderInterface->LaunchFromInstance();
}

} // namespace

PCL_MODULE_EXPORT int InstallPixInsightModule( int mode )
{
   const char* stage = "module registration";
   try
   {
      new FinderModule;

      if ( mode == InstallMode::FullInstall )
      {
         stage = "process registration";
         TheFinderProcess = new FinderProcess;
         stage = "interface registration";
         TheFinderInterface = new FinderInterface;
      }

      return 0;
   }
   catch ( const Exception& error )
   {
      Error( String( "Finder failed during " ) + stage + ": " + error.Message() ).Show();
   }
   catch ( const std::exception& error )
   {
      Error( String( "Finder failed during " ) + stage + ": " + error.what() ).Show();
   }
   catch ( ... )
   {
      Error( String( "Finder failed during " ) + stage +
             " with a non-standard exception." ).Show();
   }

   return 1;
}
