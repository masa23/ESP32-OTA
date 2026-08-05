import './App.css';
import { type MouseEvent, useCallback, useEffect, useState } from 'react';
import Settings from './components/Settings';
import HomePage from './components/HomePage';

type RoutePath = '/' | '/settings';

const getRoutePath = (): RoutePath => {
  const path = window.location.pathname.replace(/\/+$/, '');
  return path === '/settings' ? '/settings' : '/';
};

const isModifiedNavigation = (event: MouseEvent<HTMLAnchorElement>) => (
  event.button !== 0
  || event.metaKey
  || event.altKey
  || event.ctrlKey
  || event.shiftKey
);

function App() {
  const [route, setRoute] = useState<RoutePath>(getRoutePath);

  useEffect(() => {
    const handlePopState = () => setRoute(getRoutePath());
    window.addEventListener('popstate', handlePopState);

    return () => window.removeEventListener('popstate', handlePopState);
  }, []);

  const navigate = useCallback((nextRoute: RoutePath) => {
    if (nextRoute === getRoutePath()) {
      return;
    }

    window.history.pushState(null, '', nextRoute);
    setRoute(nextRoute);
  }, []);

  const handleNavigation = useCallback((nextRoute: RoutePath) => (
    event: MouseEvent<HTMLAnchorElement>
  ) => {
    if (isModifiedNavigation(event)) {
      return;
    }

    event.preventDefault();
    navigate(nextRoute);
  }, [navigate]);

  return (
    <div className="App">
      <nav className="bg-gray-800 text-white p-4">
        <div className="container mx-auto flex space-x-4">
          <a href="/" onClick={handleNavigation('/')} className="px-3 py-2 rounded hover:bg-gray-700">ホーム</a>
          <a href="/settings" onClick={handleNavigation('/settings')} className="px-3 py-2 rounded hover:bg-gray-700">設定</a>
        </div>
      </nav>

      {route === '/settings' ? <Settings /> : <HomePage />}
    </div>
  );
}

export default App;
