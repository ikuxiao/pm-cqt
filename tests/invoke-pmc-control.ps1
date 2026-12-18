param(
    [Parameter(Mandatory)] [int] $ProcessId,
    [Parameter(Mandatory)] [string] $Name,
    [Parameter(Mandatory)] [ValidateSet('Select', 'Invoke', 'Observe')] [string] $Mode
)

$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$process = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
if (!$process -or $process.MainWindowHandle -eq [IntPtr]::Zero) { exit 1 }
$window = [Windows.Automation.AutomationElement]::FromHandle($process.MainWindowHandle)
$scope = [Windows.Automation.TreeScope]::Descendants

if ($Mode -eq 'Observe') {
    $labels = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::ControlTypeProperty, [Windows.Automation.ControlType]::Text)
    foreach ($label in $window.FindAll($scope, $labels)) {
        if ($label.Current.Name.StartsWith($Name)) { exit 0 }
    }
    exit 1
}

$named = [Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::NameProperty, $Name)
foreach ($element in $window.FindAll($scope, $named)) {
    if (!$element.Current.IsEnabled -or $element.Current.IsOffscreen) { continue }
    $type = $element.Current.ControlType
    if (($Mode -eq 'Select' -and $type -eq [Windows.Automation.ControlType]::ListItem) -or
        ($Mode -eq 'Invoke' -and $type -eq [Windows.Automation.ControlType]::Button)) {
        # Resolve the target through UIA, then post the click to the test window.
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class PmcNativeClick {
    [StructLayout(LayoutKind.Sequential)] struct Point { public int X, Y; }
    [DllImport("user32.dll")] static extern bool ScreenToClient(IntPtr window, ref Point point);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr window, uint message, IntPtr button, IntPtr point);
    [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr window);
    [DllImport("user32.dll")] public static extern bool ShowWindowAsync(IntPtr window, int command);

    public static bool Click(IntPtr window, int x, int y) {
        var point = new Point { X = x, Y = y };
        if (!ScreenToClient(window, ref point)) return false;
        var position = new IntPtr((point.X & 0xffff) | ((point.Y & 0xffff) << 16));
        return PostMessage(window, 0x0201, new IntPtr(1), position) && PostMessage(window, 0x0202, IntPtr.Zero, position);
    }
}
'@
        if ([PmcNativeClick]::IsIconic($process.MainWindowHandle)) {
            # A hidden test runner can pass a minimized startup state to its Qt child.
            [void][PmcNativeClick]::ShowWindowAsync($process.MainWindowHandle, 4)
            for ($attempt = 0; $attempt -lt 10 -and [PmcNativeClick]::IsIconic($process.MainWindowHandle); $attempt++) {
                Start-Sleep -Milliseconds 50
            }
            if ([PmcNativeClick]::IsIconic($process.MainWindowHandle)) { exit 1 }
        }
        $rect = $element.Current.BoundingRectangle
        if ($rect.IsEmpty -or ![PmcNativeClick]::Click($process.MainWindowHandle,
            [int]($rect.X + $rect.Width / 2), [int]($rect.Y + $rect.Height / 2))) { exit 1 }
        exit 0
    }
}
exit 1
